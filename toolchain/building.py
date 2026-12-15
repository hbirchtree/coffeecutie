#!/usr/bin/env python3
"""
building.py — Python replacement for toolchain/building.sh

Each build is represented as a BuildPlan: an ordered list of Steps that can
be printed (--list-steps) or executed.  Pass --dry-run to rehearse without
running any commands.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import platform as _platform
from contextlib import contextmanager
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable


# ---------------------------------------------------------------------------
# Host detection
# ---------------------------------------------------------------------------

@dataclass
class HostInfo:
    os: str    # "linux" | "darwin"
    arch: str  # "x86_64" | "aarch64"
    build_mode: str = "rel"  # dbg | rel

    @property
    def triplet(self) -> str:
        """e.g. x64-linux-native or x64-osx"""
        a = "x64" if self.arch == "x86_64" else "arm64"
        return f"{a}-linux-native" if self.os == "linux" else f"{a}-osx"

    @property
    def triplet_(self) -> str:
        """Triplet without the -native suffix, e.g. x64-linux or x64-osx"""
        a = "x64" if self.arch == "x86_64" else "arm64"
        return f"{a}-linux" if self.os == "linux" else f"{a}-osx"

    @staticmethod
    def detect() -> "HostInfo":
        sys_name = _platform.system().lower()
        machine = _platform.machine()
        if sys_name not in ("linux", "darwin"):
            sys.exit(f"::error::Unsupported host OS: {sys_name}")
        if machine not in ("x86_64", "aarch64", "arm64"):
            sys.exit(f"::error::Unsupported host architecture: {machine}")
        return HostInfo(
            os=sys_name,
            arch="aarch64" if machine == "arm64" else machine,
        )


# ---------------------------------------------------------------------------
# Target specification
# ---------------------------------------------------------------------------

@dataclass
class TargetSpec:
    platform: str
    architecture: str
    sysroot: str
    build_mode: str = "dbg"        # dbg | rel | reldeb
    cmake_target: str | None = None

    @staticmethod
    def parse(spec: str) -> "TargetSpec":
        """
        Parse 'platform:arch:sysroot[:mode][/cmake_target]'

        Examples:
          desktop:x86_64-buildroot-linux-gnu:multi
          desktop:x86_64-buildroot-linux-gnu:multi:rel/game
          web:wasm32:emscripten
        """
        cmake_target = None
        if "/" in spec:
            spec, cmake_target = spec.split("/", 1)
        parts = spec.split(":")
        if len(parts) < 2:
            sys.exit(f"::error::Invalid target '{spec}': expected platform:arch[:sysroot]")
        return TargetSpec(
            platform=parts[0],
            architecture=parts[1],
            sysroot=parts[2] if len(parts) > 2 else "",
            build_mode=parts[3] if len(parts) > 3 else "dbg",
            cmake_target=cmake_target,
        )

    @property
    def preset(self) -> str:
        if self.sysroot:
            return f"{self.platform}-{self.architecture}-{self.sysroot}"
        return f"{self.platform}-{self.architecture}"

    @property
    def build_preset(self) -> str:
        mode = self.build_mode
        return f"{self.preset}-{mode}"

    @property
    def cmake_build_type(self) -> str:
        return {"rel": "Release", "reldeb": "RelWithDebInfo"}.get(self.build_mode, "Debug")

    @property
    def is_linux(self) -> bool:
        return "linux" in self.architecture

    @property
    def is_windows(self) -> bool:
        return "windows" in self.architecture

    @property
    def is_macos(self) -> bool:
        return "osx" in self.architecture

    @property
    def is_downloadable(self) -> bool:
        return any(x in self.architecture for x in ("-linux-", "powerpc", "mingw32"))


# ---------------------------------------------------------------------------
# Step types
# ---------------------------------------------------------------------------

@dataclass
class Step:
    """A program invocation with explicit command, arguments, and environment."""
    name: str
    cmd: list[str]
    env: dict[str, str] = field(default_factory=dict)
    cwd: Path | None = None
    description: str = ""
    skip_if: Callable[[], bool] | None = None
    skip_reason: str = ""

    def display(self, index: int) -> None:
        desc = f" — {self.description}" if self.description else ""
        print(f"  [{index}] {self.name}{desc}")
        print(f"       CMD  : {' '.join(self.cmd)}")
        if self.env:
            items = list(self.env.items())
            print(f"       ENV  : {items[0][0]}={items[0][1]}")
            for k, v in items[1:]:
                print(f"              {k}={v}")
        if self.cwd:
            print(f"       CWD  : {self.cwd}")
        if self.skip_reason:
            print(f"       SKIP : {self.skip_reason}")


@dataclass
class SourceEnvStep:
    """Sources a shell script and merges its exports into the running environment."""
    name: str
    script: Path
    description: str = ""

    def display(self, index: int) -> None:
        desc = f" — {self.description}" if self.description else ""
        print(f"  [{index}] {self.name}{desc}")
        print(f"       SOURCE: {self.script}")


@dataclass
class PythonStep:
    """Runs a Python callable — for OS operations (mkdir, symlink, download, etc.)."""
    name: str
    fn: Callable[[], None]
    description: str = ""
    skip_if: Callable[[], bool] | None = None
    skip_reason: str = ""

    def display(self, index: int) -> None:
        desc = f" — {self.description}" if self.description else ""
        print(f"  [{index}] {self.name}{desc}")
        if self.skip_reason:
            print(f"       SKIP : {self.skip_reason}")


AnyStep = Step | SourceEnvStep | PythonStep


# ---------------------------------------------------------------------------
# BuildPlan
# ---------------------------------------------------------------------------

class BuildPlan:
    def __init__(self, name: str):
        self.name = name
        self.steps: list[AnyStep] = []

    def add(self, step: AnyStep) -> "BuildPlan":
        self.steps.append(step)
        return self

    def extend(self, other: "BuildPlan") -> "BuildPlan":
        self.steps.extend(other.steps)
        return self

    def print_steps(self) -> None:
        print(f"\nBuildPlan: {self.name}\n")
        for i, step in enumerate(self.steps, 1):
            step.display(i)
            print()

    def execute(self, dry_run: bool = False) -> None:
        Runner().run_plan(self, dry_run=dry_run)


# ---------------------------------------------------------------------------
# Runner
# ---------------------------------------------------------------------------

class Runner:
    def __init__(self, base_env: dict[str, str] | None = None):
        self.env: dict[str, str] = dict(base_env if base_env is not None else os.environ)

    def run_plan(self, plan: BuildPlan, dry_run: bool = False) -> None:
        if dry_run:
            plan.print_steps()
            return
        for step in plan.steps:
            # Evaluate skip_if once so the result can be used for both the
            # group title and the execution branch below.
            skipped = (
                not isinstance(step, SourceEnvStep)
                and step.skip_if is not None
                and step.skip_if()
            )

            if isinstance(step, SourceEnvStep):
                title = f"[source] {step.name}"
            elif isinstance(step, PythonStep):
                title = (
                    f"[skip]   {step.name}: {step.skip_reason}"
                    if skipped
                    else f"[python] {step.name}: {step.description}"
                )
            else:
                title = (
                    f"[skip]   {step.name}: {step.skip_reason}"
                    if skipped
                    else f"[run]    {step.name}: {' '.join(step.cmd)}"
                )

            with _ci_group(title):
                _banner(title)
                if isinstance(step, SourceEnvStep):
                    self._absorb_shell_env(step.script)
                elif isinstance(step, PythonStep):
                    if not skipped:
                        step.fn()
                else:
                    if skipped:
                        # Env side-effects still apply so later steps see the
                        # variables even when the step itself was skipped.
                        self.env.update(step.env)
                    else:
                        merged = {**self.env, **step.env}
                        subprocess.run(
                            step.cmd,
                            env=merged,
                            cwd=str(step.cwd or Path.cwd()),
                            check=True,
                        )
                        self.env.update(step.env)

    def _absorb_shell_env(self, script: Path) -> None:
        """Source a shell script and merge its environment into self.env."""
        result = subprocess.run(
            ["bash", "-c", f"source {script} && env -0"],
            capture_output=True,
            text=True,
            check=True,
        )
        for item in result.stdout.split("\0"):
            if "=" in item:
                k, v = item.split("=", 1)
                self.env[k] = v


def _banner(msg: str) -> None:
    print(f"\n:: {msg}", flush=True)


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

def get_preset_value(
    base_dir: Path,
    preset: str,
    variable: str,
    extra_env: dict[str, str] | None = None,
) -> str:
    """Query a CMake preset for the value of an environment or cache variable.

    extra_env is merged on top of os.environ before invoking cmake.
    HOST_TOOLCHAIN_TRIPLET must be present for presets that include
    platform-specific sub-files.
    """
    env = {**os.environ, **(extra_env or {})}
    result = subprocess.run(
        ["cmake", "-S", str(base_dir), "--log-level", "DEBUG", "-N", "--preset", preset],
        capture_output=True,
        text=True,
        env=env,
    )
    for line in result.stdout.splitlines():
        if variable in line:
            parts = line.split('"')
            if len(parts) >= 2:
                return parts[1]
    return ""


def load_build_json(base_dir: Path) -> dict:
    path = base_dir / ".build.json"
    return json.loads(path.read_text()) if path.exists() else {}


def require_tool(name: str) -> str:
    path = shutil.which(name)
    if not path:
        sys.exit(f"::error::Required tool not found in PATH: {name}")
    return path


def check_programs(*names: str) -> None:
    """Check that all named programs exist on PATH.

    Reports every missing program in one message rather than failing on the
    first, so the user can install everything in one go.
    """
    missing = [n for n in names if shutil.which(n) is None]
    if missing:
        lines = "\n".join(f"  - {m}" for m in missing)
        sys.exit(f"::error::Required programs not found in PATH:\n{lines}")


def resolve_vcpkg_root() -> str:
    vcpkg = shutil.which("vcpkg")
    if not vcpkg:
        sys.exit("::error::vcpkg not found in PATH")
    return str(Path(os.path.realpath(vcpkg)).parent)


def host_tools_dir(host: HostInfo, base_dir: Path) -> Path:
    """Path to the vcpkg-installed tools directory for host tools."""
    if host.os == "darwin":
        return (
            base_dir
            / f"multi_build/{host.triplet}/vcpkg_installed/{host.triplet}/tools"
        )
    return base_dir / "multi_build/x64-linux-native/vcpkg_installed/x64-linux/tools"


def _is_ci() -> bool:
    return os.environ.get("CI", "").lower() in ("true", "1")


def _own_cgroup() -> Path | None:
    """cgroup v2 directory of this process, or None."""
    try:
        rel = Path("/proc/self/cgroup").read_text().split("0::", 1)[1].split()[0]
    except (OSError, IndexError):
        return None
    return Path("/sys/fs/cgroup") / rel.lstrip("/")


def _enter_build_cgroup() -> None:
    """Move this process into a `build` cgroup capped at a fraction of the
    container's memory, so an OOM kills a compiler instead of the shell.

    Only applies inside a delegated cgroup v2 namespace with a memory limit
    (docker's default). The container's processes are first moved into an
    `init` leaf, because cgroup v2 refuses to enable controllers on a group
    that still has processes. BUILD_MEMORY_FRACTION (default 0.8, 0 = off).
    """
    fraction = float(os.environ.get("BUILD_MEMORY_FRACTION", "0.8"))
    root = Path("/sys/fs/cgroup")
    if fraction <= 0 or _own_cgroup() not in (root, root / "init"):
        return
    try:
        limit = int((root / "memory.max").read_text())
    except (OSError, ValueError):
        return
    build = root / "build"
    try:
        if "memory" not in (root / "cgroup.subtree_control").read_text().split():
            (root / "init").mkdir(exist_ok=True)
            # Loop: processes may fork into the root while we move them.
            for _ in range(10):
                pids = (root / "cgroup.procs").read_text().split()
                if not pids:
                    break
                for pid in pids:
                    try:
                        (root / "init" / "cgroup.procs").write_text(pid)
                    except OSError:
                        pass  # exited meanwhile
            (root / "cgroup.subtree_control").write_text("+memory")
        build.mkdir(exist_ok=True)
        (build / "memory.max").write_text(str(int(limit * fraction)))
        (build / "cgroup.procs").write_text(str(os.getpid()))
    except OSError as e:
        print(f":: could not set up build cgroup ({e}); building uncapped")
        return
    print(
        f":: build cgroup capped at {_fmt_bytes(int(limit * fraction))} "
        f"({fraction:.0%} of container)"
    )


def _cgroup_memory_limit() -> int | None:
    """Effective cgroup memory limit in bytes, or None if unlimited.

    Handles cgroup v2 (memory.max/memory.high) and v1
    (memory.limit_in_bytes). Values at or above total system RAM are
    treated as unlimited.
    """
    def read_limit(path: Path) -> int | None:
        try:
            text = path.read_text().strip()
        except OSError:
            return None
        if text == "max":
            return None
        try:
            return int(text)
        except ValueError:
            return None

    own = _own_cgroup()
    limits = [
        lim
        for lim in (
            read_limit(Path("/sys/fs/cgroup/memory.max")),
            read_limit(Path("/sys/fs/cgroup/memory.high")),
            read_limit(own / "memory.max") if own else None,
            read_limit(own / "memory.high") if own else None,
            read_limit(Path("/sys/fs/cgroup/memory/memory.limit_in_bytes")),
        )
        if lim is not None
    ]
    if not limits:
        return None
    limit = min(limits)

    try:
        total = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES")
        if limit >= total:
            return None
    except (ValueError, OSError):
        pass
    return limit


def _cgroup_cpu_limit() -> int:
    """Effective CPU count, honouring cgroup CPU quota if one is set."""
    cpus = os.cpu_count() or 1
    try:
        quota_s, period_s = (
            Path("/sys/fs/cgroup/cpu.max").read_text().split()
        )
        if quota_s != "max":
            cpus = min(cpus, max(1, int(quota_s) // int(period_s)))
    except (OSError, ValueError):
        pass
    return cpus


def _container_build_limits() -> tuple[int, int] | None:
    """(compile_jobs, link_jobs) derived from cgroup limits, or None.

    Heavy template TUs peak around 2 GB and links around 6 GB, so
    parallelism is capped at limit/2GB compiles and limit/6GB links to
    keep the build inside the container's memory budget.
    """
    limit = _cgroup_memory_limit()
    if limit is None:
        return None
    mem_gb = limit / (1 << 30)
    cpus = _cgroup_cpu_limit()
    compile_jobs = max(1, min(cpus, int(mem_gb / 2)))
    link_jobs = max(1, min(compile_jobs, int(mem_gb / 6)))
    return compile_jobs, link_jobs


def _fmt_bytes(n: int) -> str:
    v = float(n)
    for unit in ("B", "KB", "MB", "GB"):
        if v < 1024:
            return f"{v:.1f} {unit}"
        v /= 1024
    return f"{v:.1f} TB"


def _dir_stats(path: Path) -> tuple[int, int]:
    """Return (file_count, total_bytes) for all files under path."""
    files = [f for f in path.rglob("*") if f.is_file()]
    return len(files), sum(f.stat().st_size for f in files)


@contextmanager
def _ci_group(title: str):
    if _is_ci():
        print(f"::group::{title}", flush=True)
    try:
        yield
    finally:
        if _is_ci():
            print("::endgroup::", flush=True)


# ---------------------------------------------------------------------------
# Plan: download mold linker
# ---------------------------------------------------------------------------

def download_mold_plan(host: HostInfo, base_dir: Path) -> BuildPlan:
    plan = BuildPlan("download-mold")
    if host.os != "linux":
        return plan

    bin_dir = base_dir / "multi_build/compilers/bin"
    mold_ver = "2.41.0"
    mold_stamp_id = f"v{mold_ver}"
    mold_arch = host.arch  # "x86_64" or "aarch64"
    mold_tarball = f"mold-{mold_ver}-{mold_arch}-linux.tar.gz"
    mold_url = (
        f"https://github.com/rui314/mold/releases/download"
        f"/v{mold_ver}/{mold_tarball}"
    )
    mold_path = bin_dir / "mold"
    mold_stamp_path = bin_dir / "mold.version"

    def _mold_up_to_date(p=mold_path, s=mold_stamp_path, sid=mold_stamp_id) -> bool:
        return p.exists() and s.exists() and s.read_text().strip() == sid

    def _download_mold(
        bd=bin_dir, url=mold_url, ver=mold_ver, arch=mold_arch,
        p=mold_path, s=mold_stamp_path, sid=mold_stamp_id,
    ) -> None:
        install_dir = bd.parent  # multi_build/compilers/
        tarball = install_dir / f"mold-{ver}-{arch}-linux.tar.gz"
        subprocess.run(["curl", "-fsSL", url, "-o", str(tarball)], check=True)
        # Extract bin/, lib/, and libexec/ — skip share/ (docs only).
        # --strip-components=1 drops the top-level "mold-X.Y.Z-arch-linux/"
        # prefix so bin/mold lands at multi_build/compilers/bin/mold and
        # mold can find lib/mold/mold-wrapper.so and libexec/mold/ld via
        # relative paths from its own location.
        subprocess.run(
            [
                "tar", "xf", str(tarball),
                "-C", str(install_dir),
                "--strip-components=1",
                "--exclude=*/share",
            ],
            check=True,
        )
        tarball.unlink(missing_ok=True)
        p.chmod(p.stat().st_mode | 0o111)
        s.write_text(sid)

    plan.add(PythonStep(
        name="mkdir-compilers-bin",
        fn=lambda: bin_dir.mkdir(parents=True, exist_ok=True),
        description=f"Create {bin_dir}",
    ))
    plan.add(PythonStep(
        name="download-mold",
        fn=_download_mold,
        description=f"Download and extract mold v{mold_ver} ({mold_arch}-linux)",
        skip_if=_mold_up_to_date,
        skip_reason=f"mold already at {mold_stamp_id}",
    ))
    return plan


# ---------------------------------------------------------------------------
# Plan: download host tools (clang-format, clang-tidy static binaries)
# ---------------------------------------------------------------------------

def download_host_tools_plan(host: HostInfo, base_dir: Path) -> BuildPlan:
    plan = BuildPlan("download-host-tools")
    bin_dir = base_dir / "multi_build/compilers/bin"
    clang_ver = 20
    release_tag = "master-796e77c"
    stamp_id = f"{clang_ver}-{release_tag}"

    suffix_map = {
        "x64-linux-native": "linux-amd64",
        "x64-osx": "macosx-amd64",
        "arm64-osx": "macosx-arm-arm64",
    }
    tool_suffix = suffix_map.get(host.triplet, "")

    plan.add(PythonStep(
        name="mkdir-compilers-bin",
        fn=lambda: bin_dir.mkdir(parents=True, exist_ok=True),
        description=f"Create {bin_dir}",
    ))

    base_url = (
        "https://github.com/muttleyxd/clang-tools-static-binaries"
        f"/releases/download/{release_tag}"
    )
    for tool in ("format", "tidy"):
        tool_path = bin_dir / f"clang-{tool}"
        stamp_path = bin_dir / f"clang-{tool}.version"
        url = f"{base_url}/clang-{tool}-{clang_ver}_{tool_suffix}"

        def _up_to_date(p=tool_path, s=stamp_path, sid=stamp_id) -> bool:
            return p.exists() and s.exists() and s.read_text().strip() == sid

        plan.add(Step(
            name=f"download-clang-{tool}",
            cmd=["curl", "-fsSL", url, "-o", str(tool_path)],
            description=f"Download clang-{tool} v{clang_ver} ({tool_suffix})",
            skip_if=_up_to_date,
            skip_reason=f"clang-{tool} already at {stamp_id}",
        ))
        plan.add(PythonStep(
            name=f"chmod-clang-{tool}",
            fn=lambda p=tool_path: p.chmod(p.stat().st_mode | 0o111),
            description=f"Make {tool_path} executable",
            skip_if=lambda p=tool_path: not p.exists(),
            skip_reason="tool was not downloaded",
        ))
        plan.add(PythonStep(
            name=f"stamp-clang-{tool}",
            fn=lambda s=stamp_path, sid=stamp_id: s.write_text(sid),
            description=f"Write version stamp {stamp_path.name}",
            skip_if=_up_to_date,
            skip_reason=f"stamp already at {stamp_id}",
        ))

    return plan


# ---------------------------------------------------------------------------
# Plan: build host tools
# ---------------------------------------------------------------------------

def host_tools_plan(host: HostInfo, base_dir: Path) -> BuildPlan:
    plan = BuildPlan(f"host-tools — {host.triplet}")

    if os.environ.get("BUILD_HOST_TOOLS", "1") != "1":
        if _is_ci():
            build_dir = base_dir / f"multi_build/host-{host.triplet}"

            def trim_host_build(d=build_dir):
                obj_files = [f for s in ("*.o", "*.a") for f in d.rglob(s)]
                obj_bytes = sum(f.stat().st_size for f in obj_files)
                for f in obj_files:
                    f.unlink(missing_ok=True)
                print(f"  Removed {len(obj_files)} object files ({_fmt_bytes(obj_bytes)} freed)")

                bins = [f for f in (d / "bin").iterdir() if f.is_file()]
                before = sum(f.stat().st_size for f in bins)
                for f in bins:
                    subprocess.run(["strip", str(f)], check=True)
                after = sum(f.stat().st_size for f in bins)
                print(f"  Stripped {len(bins)} binaries ({_fmt_bytes(before - after)} freed)")

            plan.add(PythonStep(
                name="trim-host-toolchain",
                fn=trim_host_build,
                description="Strip .o/.a files and binaries from host build dir",
            ))
        return plan

    ninja = require_tool("ninja")
    vcpkg_root = resolve_vcpkg_root()
    host_env = {"NINJA": ninja, "VCPKG_ROOT": vcpkg_root}

    limits = _container_build_limits()
    if limits and "CMAKE_BUILD_PARALLEL_LEVEL" not in os.environ:
        host_env["CMAKE_BUILD_PARALLEL_LEVEL"] = str(limits[0])

    plan.add(Step(
        name="host-tools-configure",
        cmd=["cmake", "--preset", f"host-{host.triplet}"],
        env=host_env,
        cwd=base_dir,
        description=f"Configure host tools (preset host-{host.triplet})",
    ))
    plan.add(Step(
        name="host-tools-build",
        cmd=["cmake", "--build", "--preset", f"host-{host.triplet}-{host.build_mode}"],
        env=host_env,
        cwd=base_dir,
        description=f"Build host tools ({host.build_mode})",
    ))

    if _is_ci():
        bin_dir = base_dir / f"multi_build/host-{host.triplet}/bin"

        def strip_host_binaries(d=bin_dir):
            bins = [f for f in d.iterdir() if f.is_file()]
            before = sum(f.stat().st_size for f in bins)
            for f in bins:
                subprocess.run(["strip", str(f)], check=True)
            after = sum(f.stat().st_size for f in bins)
            print(f"  Stripped {len(bins)} binaries ({_fmt_bytes(before - after)} freed)")

        plan.add(PythonStep(
            name="strip-host-binaries",
            fn=strip_host_binaries,
            description=f"Strip debug symbols from host binaries in {bin_dir}",
        ))
    else:
        plan.extend(download_host_tools_plan(host, base_dir))

    plan.extend(download_mold_plan(host, base_dir))
    return plan


# ---------------------------------------------------------------------------
# Plan: toolchain download and extraction
# ---------------------------------------------------------------------------

def toolchain_download_plan(
    base_dir: Path,
    toolchain_root: Path,
    toolchain_ver: str,
    download_name: str,
    gh_repo: str,
) -> BuildPlan:
    plan = BuildPlan(f"toolchain-download — {download_name} @ {toolchain_ver}")

    meta_dir = base_dir / "multi_build/compilers/meta"
    registry_file = meta_dir / f"{toolchain_ver}.json"

    plan.add(PythonStep(
        name="mkdir-meta",
        fn=lambda: meta_dir.mkdir(parents=True, exist_ok=True),
        description=f"Create {meta_dir}",
    ))
    plan.add(Step(
        name="download-registry",
        cmd=[
            "gh", "release", "download",
            "-R", gh_repo,
            "-D", str(meta_dir),
            toolchain_ver,
            "-p", "registry.json",
        ],
        description=f"Fetch release registry for {toolchain_ver} from {gh_repo}",
        skip_if=lambda: registry_file.exists(),
        skip_reason=f"{registry_file.name} already cached",
    ))

    def rename_registry(meta=meta_dir, dst=registry_file):
        src = meta / "registry.json"
        if src.exists() and not dst.exists():
            src.rename(dst)

    plan.add(PythonStep(
        name="rename-registry",
        fn=rename_registry,
        description=f"Rename registry.json → {registry_file.name}",
        skip_if=lambda: registry_file.exists(),
        skip_reason=f"{registry_file.name} already exists",
    ))

    # The base name used to look up the entry in the registry is the
    # download_name with any trailing _<sysroot> suffix removed, matching the
    # shell's ${1%_*} expansion.
    base_name = download_name.rsplit("_", 1)[0]

    def download_and_extract(
        root=toolchain_root,
        reg=registry_file,
        repo=gh_repo,
        ver=toolchain_ver,
        bn=base_name,
    ):
        registry = json.loads(reg.read_text())
        entry = next((e for e in registry if e.get("name") == bn), None)
        if not entry:
            sys.exit(f"::error::No toolchain entry for '{bn}' in {reg}")

        compiler_fn = entry.get("compiler", "")
        manifest_fn = entry.get("manifest", "")
        if not compiler_fn:
            sys.exit(f"::error::No compiler file listed for '{bn}' in registry")

        root.mkdir(parents=True, exist_ok=True)

        print(f"  Downloading {compiler_fn}")
        subprocess.run(
            ["gh", "release", "download", "-R", repo, ver, "-p", compiler_fn],
            cwd=str(root), check=True,
        )
        (root / compiler_fn).rename(root / "compiler.tar.xz")

        if manifest_fn:
            print(f"  Downloading {manifest_fn}")
            subprocess.run(
                ["gh", "release", "download", "-R", repo, ver, "-p", manifest_fn],
                cwd=str(root), check=True,
            )
            manifest_path = root / "compiler.manifest"
            (root / manifest_fn).rename(manifest_path)
            print(manifest_path.read_text())

        print("  Extracting compiler.tar.xz")
        old_umask = os.umask(0o022)
        try:
            subprocess.run(
                [
                    "tar", "x",
                    "--exclude=*/sysroot/dev",
                    "--no-same-owner",
                    "--no-same-permissions",
                    "--file=compiler.tar.xz",
                ],
                cwd=str(root), check=True,
            )
        finally:
            os.umask(old_umask)

        subprocess.run(["chmod", "-R", "u+w", str(root.resolve())], check=True)

    plan.add(PythonStep(
        name="toolchain-download-extract",
        fn=download_and_extract,
        description=f"Download + extract {download_name} into {toolchain_root}",
        skip_if=lambda: toolchain_root.is_dir(),
        skip_reason=f"{toolchain_root} already exists",
    ))

    return plan


# ---------------------------------------------------------------------------
# Plan: cmake configure + build  (shared core of every build type)
# ---------------------------------------------------------------------------

def configure_and_build_plan(
    target: TargetSpec,
    base_dir: Path,
    env: dict[str, str],
    cmake_args: list[str] | None = None,
) -> BuildPlan:
    cmake_args = cmake_args or []
    plan = BuildPlan(f"configure-and-build — {target.preset}")

    # Inside a memory-limited cgroup (docker etc.) ninja's default of
    # nproc+2 jobs easily overshoots the limit and gets the container
    # OOM-killed. Derive job counts from the limit instead, unless the
    # user already chose their own pools or parallelism.
    build_env = {"BUILD_TYPE": target.cmake_build_type}
    limits = _container_build_limits()
    if limits and not any("CMAKE_JOB_POOL" in a for a in cmake_args):
        compile_jobs, link_jobs = limits
        cmake_args = cmake_args + [
            f"-DCMAKE_JOB_POOLS=compile_pool={compile_jobs};link_pool={link_jobs}",
            "-DCMAKE_JOB_POOL_COMPILE=compile_pool",
            "-DCMAKE_JOB_POOL_LINK=link_pool",
        ]
        if "CMAKE_BUILD_PARALLEL_LEVEL" not in os.environ:
            build_env["CMAKE_BUILD_PARALLEL_LEVEL"] = str(compile_jobs)
        if "VCPKG_MAX_CONCURRENCY" not in os.environ:
            env = {**env, "VCPKG_MAX_CONCURRENCY": str(compile_jobs)}
        print(
            f":: cgroup memory limit detected — capping build at "
            f"{compile_jobs} compile / {link_jobs} link jobs"
        )

    if _is_ci():
        plan.add(PythonStep(
            name="pre-configure-space",
            fn=lambda: subprocess.run(
                ["bash", "-c", f"df -h {base_dir}/.. && du -hd2 {base_dir}"],
                check=True,
            ),
            description="Disk space summary before configure",
        ))

    plan.add(Step(
        name="configure",
        cmd=["cmake", "--preset", target.preset, *cmake_args],
        env=env,
        cwd=base_dir,
        description=f"CMake configure — preset {target.preset}",
    ))

    if _is_ci():
        vcpkg_root = env.get("VCPKG_ROOT", os.environ.get("VCPKG_ROOT", ""))
        vcpkg_triplet = get_preset_value(base_dir, target.preset, "VCPKG_TARGET_TRIPLET")
        build_dir = base_dir / "multi_build" / target.preset

        def trim_vcpkg(vr=vcpkg_root, vt=vcpkg_triplet, bd=build_dir):
            total_files, total_bytes = 0, 0

            buildtrees = Path(vr) / "buildtrees"
            if buildtrees.exists():
                n, b = _dir_stats(buildtrees)
                total_files += n
                total_bytes += b
                shutil.rmtree(buildtrees, ignore_errors=True)

            for triplet in filter(None, (vt, "x64-linux")):
                debug_dir = bd / "vcpkg_installed" / triplet / "debug"
                if debug_dir.exists():
                    n, b = _dir_stats(debug_dir)
                    total_files += n
                    total_bytes += b
                    shutil.rmtree(debug_dir, ignore_errors=True)

            print(f"  Removed {total_files} files ({_fmt_bytes(total_bytes)} freed)")

        plan.add(PythonStep(
            name="trim-vcpkg",
            fn=trim_vcpkg,
            description="Remove vcpkg buildtrees and debug libraries to save space",
        ))
        plan.add(PythonStep(
            name="post-configure-space",
            fn=lambda: subprocess.run(
                ["bash", "-c", f"df -h {base_dir}/.. && du -hd2 {base_dir}"],
                check=True,
            ),
            description="Disk space summary after configure",
        ))

    extra_flags = []
    if "JOBS" in os.environ:
        extra_flags.append(f"-j{os.environ['JOBS']}")
    build_cmd = ["cmake", "--build", "--preset", target.build_preset, *extra_flags]
    if target.cmake_target:
        build_cmd += ["--target", target.cmake_target]

    plan.add(Step(
        name="build",
        cmd=build_cmd,
        env=build_env,
        cwd=base_dir,
        description=f"CMake build — preset {target.build_preset}",
    ))

    return plan


# ---------------------------------------------------------------------------
# Helpers shared by plan factories
# ---------------------------------------------------------------------------

def _base_env(target: TargetSpec, host: HostInfo, base_dir: Path) -> dict[str, str]:
    """Common environment variables needed by every cmake configure step."""
    td = host_tools_dir(host, base_dir)
    return {
        "BUILD_TYPE": target.cmake_build_type,
        "NINJA": require_tool("ninja"),
        "VCPKG_ROOT": resolve_vcpkg_root(),
        "PROTOC_PROGRAM": str(td / "protobuf/protoc"),
        "GLSLANG_PROGRAM": str(td / "glslang/glslang"),
    }


# ---------------------------------------------------------------------------
# Plan: native  (desktop, beaglebone, maemo, raspberry, console, generic, …)
# ---------------------------------------------------------------------------

def native_plan(
    target: TargetSpec,
    host: HostInfo,
    base_dir: Path,
    build_host_tools: bool = True,
    cmake_args: list[str] | None = None,
) -> BuildPlan:
    plan = BuildPlan(
        f"native — {target.platform}:{target.architecture}:{target.sysroot}"
    )

    if build_host_tools:
        plan.extend(host_tools_plan(host, base_dir))

    toolchain_required = (
        get_preset_value(base_dir, target.preset, "TOOLCHAIN_REQUIRED") == "1"
    )
    toolchain_prefix = target.architecture

    is_gamecube = (
        f"{target.platform}-{target.architecture}".startswith("console-powerpc-eabi")
    )
    if is_gamecube:
        toolchain_prefix = "powerpc-eabi"

    env = _base_env(target, host, base_dir)
    env["TOOLCHAIN_PREFIX"] = toolchain_prefix

    if not toolchain_required:
        toolchain_ver = get_preset_value(base_dir, target.preset, "TOOLCHAIN_VERSION")
        if not toolchain_ver and target.is_downloadable:
            sys.exit(
                "No TOOLCHAIN_VERSION found in the preset.\n"
                "Add it to the cmake preset or set TOOLCHAIN_ROOT manually."
            )

        if toolchain_ver:
            if is_gamecube:
                default_root = (
                    base_dir / "multi_build/compilers/gamecube-powerpc-eabi" / toolchain_ver
                )
            else:
                default_root = (
                    base_dir
                    / "multi_build/compilers"
                    / f"{target.platform}-{target.architecture}"
                    / toolchain_ver
                )

            toolchain_root = Path(os.environ.get("TOOLCHAIN_ROOT", str(default_root)))
            toolchain_sysroot = toolchain_root / toolchain_prefix / "sysroot"

            env["TOOLCHAIN_ROOT"] = str(toolchain_root)
            env["TOOLCHAIN_SYSROOT"] = str(toolchain_sysroot)
            compilers_bin = base_dir / "multi_build/compilers/bin"
            env["PATH"] = f"{compilers_bin}:{os.environ.get('PATH', '')}:{toolchain_root / 'bin'}"

            if target.is_downloadable:
                download_name = f"{target.platform}-{target.architecture}_{target.sysroot}"
                if is_gamecube:
                    download_name = "gamecube-powerpc-eabi"
                build_json = load_build_json(base_dir)
                gh_repo = build_json.get("toolchain", {}).get("git", {}).get("repo", "")
                plan.extend(
                    toolchain_download_plan(
                        base_dir=base_dir,
                        toolchain_root=toolchain_root,
                        toolchain_ver=toolchain_ver,
                        download_name=download_name,
                        gh_repo=gh_repo,
                    )
                )

            if target.is_linux:
                build_dir = base_dir / "multi_build" / target.preset
                sysroot_cap = toolchain_sysroot

                def setup_symlinks(bd=build_dir, sr=sysroot_cap):
                    lib_dir = bd / "lib"
                    lib_dir.mkdir(parents=True, exist_ok=True)
                    for src in [
                        sr / "lib/libstdc++.so.6",
                        sr / "lib/libssp.so.0",
                        sr / "usr/lib/libbacktrace.so.0",
                    ]:
                        dst = lib_dir / src.name
                        if dst.is_symlink() or dst.exists():
                            dst.unlink()
                        dst.symlink_to(src)

                plan.add(PythonStep(
                    name="setup-stdlib-symlinks",
                    fn=setup_symlinks,
                    description=(
                        f"Symlink libstdc++/libssp/libbacktrace from sysroot into "
                        f"{build_dir}/lib/"
                    ),
                ))

    plan.extend(configure_and_build_plan(target, base_dir, env, cmake_args))
    return plan


# ---------------------------------------------------------------------------
# Plan: Emscripten / WebAssembly
# ---------------------------------------------------------------------------

def emscripten_plan(
    target: TargetSpec,
    host: HostInfo,
    base_dir: Path,
    cmake_args: list[str] | None = None,
) -> BuildPlan:
    plan = BuildPlan(
        f"emscripten — {target.platform}:{target.architecture}:{target.sysroot}"
    )
    plan.extend(host_tools_plan(host, base_dir))

    default_root = base_dir / "multi_build/compilers/emsdk"
    toolchain_root = Path(os.environ.get("TOOLCHAIN_ROOT", str(default_root)))

    build_json = load_build_json(base_dir)
    emsdk_version = (
        build_json.get("toolchain", {}).get("emsdk", {}).get("version", "latest")
    )

    patched_emscripten_cmake = (
        base_dir / "toolchain/cmake/Platform/Emscripten.cmake"
    )
    emsdk_cmake_dst = (
        toolchain_root
        / "upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake"
    )

    def clone_and_install_emsdk(root=toolchain_root, ver=emsdk_version):
        if root.is_dir():
            subprocess.run(["git", "-C", str(root), "pull", "--ff-only"], check=True)
        else:
            subprocess.run(
                [
                    "git", "clone",
                    "https://github.com/emscripten-core/emsdk.git",
                    str(root),
                ],
                check=True,
            )
        subprocess.run([str(root / "emsdk"), "install", ver], check=True)
        subprocess.run([str(root / "emsdk"), "activate", ver], check=True)
        print("::info::Transplanting patched Emscripten.cmake into EMSDK")
        shutil.copy2(patched_emscripten_cmake, emsdk_cmake_dst)

    def emsdk_up_to_date(root=toolchain_root, ver=emsdk_version):
        if not root.is_dir():
            return False
        # A user-supplied root, or an unpinned version, is used as found
        if root != default_root or ver == "latest":
            return True
        installed = root / "upstream/emscripten/emscripten-version.txt"
        return installed.is_file() and installed.read_text().strip().strip('"') == ver

    plan.add(PythonStep(
        name="emsdk-setup",
        fn=clone_and_install_emsdk,
        description=f"Clone and install emsdk {emsdk_version} into {toolchain_root}",
        skip_if=emsdk_up_to_date,
        skip_reason=f"emsdk {emsdk_version} already installed in {toolchain_root}",
    ))

    plan.add(SourceEnvStep(
        name="emsdk-env",
        script=toolchain_root / "emsdk_env.sh",
        description="Source emsdk_env.sh to configure the Emscripten environment",
    ))

    env = _base_env(target, host, base_dir)
    env.update({
        "TOOLCHAIN_PREFIX": target.architecture,
        "TOOLCHAIN_ROOT": str(toolchain_root),
        "EMSCRIPTEN": str(toolchain_root),
        "EMSDK": str(toolchain_root),
    })

    plan.extend(configure_and_build_plan(target, base_dir, env, cmake_args))
    return plan


# ---------------------------------------------------------------------------
# Plan: Xcode (macOS / iOS)
# ---------------------------------------------------------------------------

def xcode_plan(
    target: TargetSpec,
    host: HostInfo,
    base_dir: Path,
    cmake_args: list[str] | None = None,
) -> BuildPlan:
    plan = BuildPlan(
        f"xcode — {target.platform}:{target.architecture}:{target.sysroot}"
    )
    plan.extend(host_tools_plan(host, base_dir))

    env = _base_env(target, host, base_dir)
    plan.extend(configure_and_build_plan(target, base_dir, env, cmake_args))
    return plan


# ---------------------------------------------------------------------------
# Plan: Android
# ---------------------------------------------------------------------------

# Newest NDK, and the last one that still ships an API 19 sysroot
_NDK_LATEST = "31.0.16996043"
_NDK_KITKAT_SYSROOT = "25.2.9519653"


def android_plan(
    target: TargetSpec,
    host: HostInfo,
    base_dir: Path,
    cmake_args: list[str] | None = None,
) -> BuildPlan:
    plan = BuildPlan(
        f"android — {target.platform}:{target.architecture}:{target.sysroot}"
    )
    plan.extend(host_tools_plan(host, base_dir))

    default_sdk = base_dir / "multi_build/compilers/android/latest"
    android_sdk = Path(os.environ.get("ANDROID_SDK", str(default_sdk)))
    ndk_version = get_preset_value(base_dir, target.preset, "NDK_VERSION")

    sdktools_url = (
        "https://dl.google.com/android/repository"
        "/commandlinetools-linux-10406996_latest.zip"
    )
    ptools_url = (
        "https://dl.google.com/android/repository/platform-tools-latest-linux.zip"
    )

    def install_android_sdk(sdk=android_sdk):
        parent = sdk.parent
        parent.mkdir(parents=True, exist_ok=True)

        for url, name in (
            (sdktools_url, "android-sdk-tools.zip"),
            (ptools_url, "android-platform-tools.zip"),
        ):
            subprocess.run(["curl", "-fL", url, "-o", name], cwd=str(parent), check=True)

        for archive in ("android-sdk-tools.zip", "android-platform-tools.zip"):
            subprocess.run(["unzip", archive], cwd=str(parent), check=True)

        (parent / "latest/cmdline-tools").mkdir(parents=True, exist_ok=True)
        (parent / "cmdline-tools").rename(parent / "latest/cmdline-tools/latest")
        (parent / "platform-tools").rename(parent / "latest/platform-tools")

    plan.add(PythonStep(
        name="android-sdk-setup",
        fn=install_android_sdk,
        description="Download and install Android SDK tools",
        skip_if=lambda: android_sdk.is_dir(),
        skip_reason=f"{android_sdk} already present",
    ))

    # API 19 splices the newest NDK's compiler onto NDK 25's sysroot, so it needs both
    ndk_versions = [ndk_version] if _is_ci() else [_NDK_KITKAT_SYSROOT, _NDK_LATEST]
    if target.sysroot == "19":
        ndk_versions = [_NDK_KITKAT_SYSROOT, _NDK_LATEST]

    def install_android_packages(sdk=android_sdk, ndk_vers=ndk_versions):
        sdkmanager = sdk / "cmdline-tools/latest/bin/sdkmanager"
        packages = (
            ["build-tools;36.0.0"]
            + [f"ndk;{v}" for v in ndk_vers]
            + ["platforms;android-19", "platforms;android-33", "platforms;android-37.0"]
        )
        # Channel 1 (beta) is where pre-release NDKs are published
        subprocess.run(
            [str(sdkmanager), "--channel=1", "--install"] + packages,
            input="\n".join(["y"] * 14) + "\n",
            text=True,
            cwd=str(sdk),
            check=True,
        )

    plan.add(PythonStep(
        name="android-sdk-packages",
        fn=install_android_packages,
        description=f"Install Android NDK {', '.join(ndk_versions)} and platforms",
        skip_if=lambda: all((android_sdk / "ndk" / v).is_dir() for v in ndk_versions),
        skip_reason="NDKs already installed",
    ))

    # API < 21 is built with a split toolchain: the newest NDK's clang against
    # NDK 25's sysroot (r26+ dropped API < 21), plus a libc++ compiled from
    # source against that sysroot. Nobody ships that libc++, so it has to be
    # built before anything tries to link. Everything from API 21 up uses the
    # NDK's own prebuilt runtime and skips this entirely.
    api_level = target.sysroot.split("-")[0]
    if api_level.isdigit() and int(api_level) < 21:
        kitkat_overlay = (
            base_dir / "multi_build/compilers/android/kitkat-clang23/kitkat-libcxx.cmake"
        )
        plan.add(Step(
            name="android-kitkat-libcxx",
            cmd=[str(base_dir / "toolchain/android/build-kitkat-libcxx.sh")],
            env={
                "SDK_ROOT": str(android_sdk),
                "NDK_SYSROOT_VER": ndk_version,
                "NDK_CLANG_VER": _NDK_LATEST,
                "API": api_level,
            },
            cwd=base_dir,
            description=f"Build static libc++ for API {api_level}",
            skip_if=lambda: kitkat_overlay.exists(),
            skip_reason=f"{kitkat_overlay} already present",
        ))

    env = _base_env(target, host, base_dir)
    env.update({
        "ANDROID_SDK": str(android_sdk),
        "TOOLCHAIN_PREFIX": target.architecture,
        "TOOLCHAIN_ROOT": str(android_sdk / "ndk" / ndk_version),
    })

    plan.extend(configure_and_build_plan(target, base_dir, env, cmake_args))
    return plan


# ---------------------------------------------------------------------------
# Plan: MinGW / Windows cross-compilation
# ---------------------------------------------------------------------------

def mingw_plan(
    target: TargetSpec,
    host: HostInfo,
    base_dir: Path,
    cmake_args: list[str] | None = None,
) -> BuildPlan:
    plan = BuildPlan(
        f"mingw — {target.platform}:{target.architecture}:{target.sysroot}"
    )
    plan.extend(host_tools_plan(host, base_dir))

    toolchain_ver = get_preset_value(base_dir, target.preset, "TOOLCHAIN_VERSION")
    if not toolchain_ver:
        sys.exit("No TOOLCHAIN_VERSION found in the preset for MinGW build.")

    default_root = (
        base_dir / "multi_build/compilers/mingw" / target.architecture / toolchain_ver
    )
    toolchain_root = Path(os.environ.get("TOOLCHAIN_ROOT", str(default_root)))

    if target.is_downloadable:
        download_name = f"windows-{target.architecture}_posix"
        build_json = load_build_json(base_dir)
        gh_repo = build_json.get("toolchain", {}).get("git", {}).get("repo", "")
        plan.extend(
            toolchain_download_plan(
                base_dir=base_dir,
                toolchain_root=toolchain_root,
                toolchain_ver=toolchain_ver,
                download_name=download_name,
                gh_repo=gh_repo,
            )
        )

    build_dir = base_dir / "multi_build" / target.preset
    plan.add(PythonStep(
        name="mkdir-build-dir",
        fn=lambda: build_dir.mkdir(parents=True, exist_ok=True),
        description=f"Create {build_dir}",
    ))

    env = _base_env(target, host, base_dir)
    env.update({
        "TOOLCHAIN_PREFIX": target.architecture,
        "TOOLCHAIN_ROOT": str(toolchain_root),
    })

    plan.extend(configure_and_build_plan(target, base_dir, env, cmake_args))
    return plan


# ---------------------------------------------------------------------------
# Build dispatcher
# ---------------------------------------------------------------------------

_NATIVE_PLATFORMS = frozenset(
    {"desktop", "beaglebone", "maemo", "generic", "native", "raspberry", "console", "linux"}
)


def build_plan_for(
    target: TargetSpec,
    host: HostInfo,
    base_dir: Path,
    cmake_args: list[str] | None = None,
) -> BuildPlan:
    """Select and construct the correct BuildPlan for the given target."""
    if target.platform == "host":
        return host_tools_plan(host, base_dir)
    if "mingw32" in target.architecture:
        return mingw_plan(target, host, base_dir, cmake_args)
    if target.platform in _NATIVE_PLATFORMS:
        if host.os == "darwin" and target.platform == "desktop":
            return xcode_plan(target, host, base_dir, cmake_args)
        return native_plan(target, host, base_dir, cmake_args=cmake_args)
    if target.platform == "web":
        return emscripten_plan(target, host, base_dir, cmake_args)
    if target.platform in ("ios", "xcode"):
        return xcode_plan(target, host, base_dir, cmake_args)
    if target.platform == "android":
        return android_plan(target, host, base_dir, cmake_args)
    if target.platform == "windows":
        return mingw_plan(target, host, base_dir, cmake_args)
    sys.exit(f"::error::Unknown platform: {target.platform}")


# ---------------------------------------------------------------------------
# Environment helper (shared by build plans and the `env` shell command)
# ---------------------------------------------------------------------------

def _env_for_target(target: TargetSpec, host: HostInfo, base_dir: Path) -> dict[str, str]:
    """Return the full environment dict needed to build/work with *target*.

    Mirrors the env-building logic spread across the plan factories so the
    `env` subcommand can exec a shell with the same variables the build would
    use, including the cross-compiler PATH entries.
    """
    env = {**os.environ}

    if target.platform == "host":
        return env

    env.update(_base_env(target, host, base_dir))
    compilers_bin = base_dir / "multi_build/compilers/bin"
    env["PATH"] = f"{compilers_bin}:{os.environ.get('PATH', '')}"

    if target.platform == "web":
        default_root = base_dir / "multi_build/compilers/emsdk"
        toolchain_root = Path(os.environ.get("TOOLCHAIN_ROOT", str(default_root)))
        env.update({
            "TOOLCHAIN_PREFIX": target.architecture,
            "TOOLCHAIN_ROOT": str(toolchain_root),
            "EMSCRIPTEN": str(toolchain_root),
            "EMSDK": str(toolchain_root),
        })

    elif target.platform == "android":
        default_sdk = base_dir / "multi_build/compilers/android/latest"
        android_sdk = Path(os.environ.get("ANDROID_SDK", str(default_sdk)))
        ndk_version = get_preset_value(base_dir, target.preset, "NDK_VERSION")
        env.update({
            "ANDROID_SDK": str(android_sdk),
            "TOOLCHAIN_PREFIX": target.architecture,
            "TOOLCHAIN_ROOT": str(android_sdk / "ndk" / ndk_version),
        })

    elif "mingw32" in target.architecture or target.platform == "windows":
        toolchain_ver = get_preset_value(base_dir, target.preset, "TOOLCHAIN_VERSION")
        default_root = (
            base_dir / "multi_build/compilers/mingw" / target.architecture / toolchain_ver
        )
        toolchain_root = Path(os.environ.get("TOOLCHAIN_ROOT", str(default_root)))
        env.update({
            "TOOLCHAIN_PREFIX": target.architecture,
            "TOOLCHAIN_ROOT": str(toolchain_root),
        })

    elif target.platform in _NATIVE_PLATFORMS:
        toolchain_required = (
            get_preset_value(base_dir, target.preset, "TOOLCHAIN_REQUIRED") == "1"
        )
        is_gamecube = (
            f"{target.platform}-{target.architecture}".startswith("console-powerpc-eabi")
        )
        toolchain_prefix = "powerpc-eabi" if is_gamecube else target.architecture
        env["TOOLCHAIN_PREFIX"] = toolchain_prefix

        if not toolchain_required:
            toolchain_ver = get_preset_value(base_dir, target.preset, "TOOLCHAIN_VERSION")
            if toolchain_ver:
                if is_gamecube:
                    default_root = (
                        base_dir / "multi_build/compilers/gamecube-powerpc-eabi" / toolchain_ver
                    )
                else:
                    default_root = (
                        base_dir
                        / "multi_build/compilers"
                        / f"{target.platform}-{target.architecture}"
                        / toolchain_ver
                    )
                toolchain_root = Path(os.environ.get("TOOLCHAIN_ROOT", str(default_root)))
                toolchain_sysroot = toolchain_root / toolchain_prefix / "sysroot"
                env["TOOLCHAIN_ROOT"] = str(toolchain_root)
                env["TOOLCHAIN_SYSROOT"] = str(toolchain_sysroot)
                env["PATH"] = f"{toolchain_root / 'bin'}:{env.get('PATH', '')}"

    return env


# ---------------------------------------------------------------------------
# Run helper (native execution of built targets)
# ---------------------------------------------------------------------------

def _native_runnable(target: TargetSpec, host: HostInfo) -> tuple[bool, str]:
    """Whether a target's binaries can execute directly on this host.

    Returns (runnable, reason).  Cross-compiled binaries for the same OS and a
    compatible architecture (e.g. buildroot x86_64 on an x86_64 Linux host)
    run natively; foreign OS/arch combinations (mingw, arm-on-x86, …) do not.
    """
    if host.os == "linux":
        if not target.is_linux:
            return False, "target is not a Linux binary"
        a = target.architecture
        if host.arch == "x86_64":
            ok = any(x in a for x in ("x86_64", "x64", "i686", "i386"))
        elif host.arch == "aarch64":
            ok = any(x in a for x in ("aarch64", "arm64", "arm"))
        else:
            ok = host.arch in a
        if not ok:
            return False, f"arch '{a}' is not runnable on host arch '{host.arch}'"
        return True, ""
    if host.os == "darwin":
        if not target.is_macos:
            return False, "target is not a macOS binary"
        return True, ""
    return False, f"unsupported host OS '{host.os}'"


def _resolve_run_binary(bin_dir: Path, wanted: str | None) -> Path:
    """Locate the executable to run inside *bin_dir*.

    A specific binary may be requested via the /cmake_target suffix; otherwise
    the single built executable is used, or the caller is asked to disambiguate.
    """
    if not bin_dir.is_dir():
        sys.exit(
            f"::error::No build output at {bin_dir}\n"
            "Build the target first, e.g. `cb build <target>`."
        )
    execs = sorted(
        f for f in bin_dir.iterdir() if f.is_file() and os.access(f, os.X_OK)
    )
    if wanted:
        chosen = bin_dir / wanted
        if not chosen.is_file():
            avail = ", ".join(f.name for f in execs) or "(none)"
            sys.exit(f"::error::No binary '{wanted}' in {bin_dir}. Available: {avail}")
        return chosen
    if not execs:
        sys.exit(f"::error::No executables in {bin_dir}. Build the target first.")
    if len(execs) > 1:
        names = ", ".join(f.name for f in execs)
        sys.exit(
            f"::error::Multiple binaries in {bin_dir}: {names}\n"
            "Specify one with `cb run <target>/<binary>`."
        )
    return execs[0]


def _vcpkg_lib_dir(build_dir: Path) -> Path | None:
    """vcpkg's lib dir for the triplet and build type *build_dir* was configured with."""
    try:
        cache = (build_dir / "CMakeCache.txt").read_text()
    except OSError:
        return None
    values = dict(re.findall(r"^(VCPKG_TARGET_TRIPLET|CMAKE_BUILD_TYPE):\w+=(.*)$", cache, re.M))
    triplet = values.get("VCPKG_TARGET_TRIPLET")
    if not triplet:
        return None
    root = build_dir / "vcpkg_installed" / triplet
    return root / "debug" / "lib" if values.get("CMAKE_BUILD_TYPE") == "Debug" else root / "lib"


def cmd_run(
    target: TargetSpec,
    host: HostInfo,
    base_dir: Path,
    prog_args: list[str],
    dry_run: bool,
    use_gdb: bool = False,
    use_valgrind_tool: str | None = None,
    use_heaptrack: bool = False
) -> None:
    """Run a natively-supported built target, forwarding *prog_args* to it."""
    runnable, why = _native_runnable(target, host)
    if not runnable:
        sys.exit(f"::error::Target {target.preset} is not natively runnable: {why}")

    build_dir = base_dir / "multi_build" / target.preset
    binary = _resolve_run_binary(build_dir / "bin", target.cmake_target)

    env = {**os.environ}
    ld_var = "DYLD_LIBRARY_PATH" if host.os == "darwin" else "LD_LIBRARY_PATH"
    # Binaries have no RPATH (CMAKE_SKIP_RPATH), so shared vcpkg ports go here too
    lib_dirs = [d for d in (build_dir / "lib", _vcpkg_lib_dir(build_dir)) if d and d.is_dir()]
    if lib_dirs:
        prev = env.get(ld_var, "")
        env[ld_var] = ":".join([*map(str, lib_dirs), *([prev] if prev else [])])

    cmd = [str(binary), *prog_args]
    if use_gdb:
        cmd = [
            "gdb",
            "--eval-command=set debuginfod enabled off",
            "--args"
        ] + cmd
    elif use_valgrind_tool is not None:
        cmd = [
            "valgrind",
            f"--tool={use_valgrind_tool}"
        ] + cmd
    elif use_heaptrack:
        cmd = ["heaptrack"] + cmd

    if dry_run:
        print(f"Would run (cwd={base_dir}):")
        if lib_dirs:
            print(f"  {ld_var}={env[ld_var]}")
        print(f"  {' '.join(cmd)}")
        return

    # Run from the repo root so relative paths (assets, maps, dummy-plug
    # configs) resolve the same way as in the documented invocations.
    os.chdir(str(base_dir))
    if use_gdb:
        os.execvpe("gdb", cmd, env)
    elif use_valgrind_tool is not None:
        os.execvpe("valgrind", cmd, env)
    elif use_heaptrack:
        os.execvpe("heaptrack", cmd, env)
    else:
        os.execvpe(str(binary), cmd, env)


# ---------------------------------------------------------------------------
# Subcommand helpers
# ---------------------------------------------------------------------------

# GCC-specific flags that clang-tidy doesn't understand:
#   -fmodule-mapper=<path>  per-TU module-mapper file
#   -fmodules-ts            C++ modules TS enable
#   -fdeps-format=<fmt>     P1689 dependency scanning output format
_GCC_STRIP_FLAGS = re.compile(r"-fmodule-mapper=\S+|-fmodules-ts|-fdeps-format=\S+")


def _gcc_implicit_includes(toolchain_root: Path) -> list[Path]:
    """GCC dirs injected implicitly at compile time; absent from compile_commands.json."""
    dirs: list[Path] = []
    for p in sorted(toolchain_root.glob("compiler/lib/gcc/*/*/include")):
        if p.is_dir():
            dirs.append(p)
    for p in sorted(toolchain_root.glob("compiler/lib/gcc/*/*/include-fixed")):
        if p.is_dir():
            dirs.append(p)
    for cxx in sorted(toolchain_root.glob("compiler/*/include/c++/*")):
        if cxx.is_dir():
            dirs.append(cxx)
            for sub in sorted(cxx.iterdir()):
                if sub.is_dir():
                    dirs.append(sub)
    return dirs


def _tidy_compile_db(db_path: Path) -> Path:
    """Strip GCC-specific flags and inject implicit includes; return dir of filtered copy."""
    db = json.loads(db_path.read_text())

    extra_isystem: list[str] = []
    if db:
        compiler = Path(db[0]["command"].split()[0])
        if compiler.is_absolute() and compiler.parent.name == "bin":
            toolchain_root = compiler.parent.parent
            extra_isystem = [
                f"-isystem{p}" for p in _gcc_implicit_includes(toolchain_root)
            ]

    suffix = (" " + " ".join(extra_isystem)) if extra_isystem else ""
    for entry in db:
        entry["command"] = _GCC_STRIP_FLAGS.sub("", entry["command"]) + suffix

    out_dir = db_path.parent.with_suffix(".tidy")
    out_dir.mkdir(exist_ok=True)
    (out_dir / "compile_commands.json").write_text(json.dumps(db, indent=2))
    return out_dir


def _source_dirs(base_dir: Path) -> list[Path]:
    return [base_dir / d for d in ("examples", "src", "tools") if (base_dir / d).exists()]


def _all_source_files(base_dir: Path) -> list[Path]:
    files: list[Path] = []
    for d in _source_dirs(base_dir):
        files.extend(d.rglob("*.cpp"))
        files.extend(d.rglob("*.h"))
    return files


def cmd_print_env(preset: str, base_dir: Path) -> None:
    """Print the environment variables for a cmake preset."""
    result = subprocess.run(
        ["cmake", "-N", "--log-level", "DEBUG", "--preset", preset],
        capture_output=True,
        text=True,
        cwd=str(base_dir),
    )
    in_env = False
    for line in result.stdout.splitlines():
        if "Preset environment variables" in line:
            in_env = True
            continue
        if in_env:
            stripped = line.strip()
            if not stripped:
                break
            print(stripped)
    print(f"NINJA={require_tool('ninja')}")
    print(f"VCPKG_ROOT={resolve_vcpkg_root()}")
    if re.match(r"^web-wasm", preset):
        emsdk = base_dir / "compilers/emsdk"
        print(f"EMSCRIPTEN={emsdk}")
        print(f"EMSDK={emsdk}")
        print(f"PATH={emsdk}/upstream/bin:{os.environ.get('PATH', '')}")


_ARCH_RE = re.compile(
    r'^('
    r'[a-z0-9_]+(?:v[0-9]+)?-buildroot-linux-gnu[a-z0-9]*'  # buildroot triple
    r'|[a-z0-9_]+-w64-mingw32'                                # MinGW triple
    r'|[a-z0-9]+-eabi'                                        # bare EABI triple
    r'|[a-z0-9]+-(?:linux|darwin|osx)'                        # native OS triple
    r'|[a-z0-9]+(?:-[a-z][a-z0-9]*)?'                        # short / android arch
    r')-(.+)$'
)


def _split_preset_name(name: str) -> tuple[str, str, str] | None:
    """Split a preset name 'platform-arch-sysroot' into its three parts.

    Both arch and sysroot can contain hyphens, so a simple rsplit is not
    sufficient.  The arch pattern is matched most-specific-first so that e.g.
    'arm-buildroot-linux-gnueabihf' is captured whole rather than just 'arm'.
    """
    try:
        dash = name.index('-')
    except ValueError:
        return None
    platform = name[:dash]
    rest = name[dash + 1:]
    m = _ARCH_RE.match(rest)
    if m:
        return platform, m.group(1), m.group(2)
    # Two-part preset: platform-arch with no sysroot (e.g. native-linux)
    if re.match(r'^[a-z][a-z0-9_-]*$', rest):
        return platform, rest, ""
    return None


def _list_presets(base_dir: Path) -> None:
    """Print available targets using cmake --list-presets for condition filtering."""
    result = subprocess.run(
        ["cmake", "-S", str(base_dir), "--list-presets"],
        capture_output=True,
        text=True,
    )
    # Each visible preset line looks like:  "name" - Description
    line_pat = re.compile(r'^\s+"([^"]+)"(?:\s+-\s+(.*))?$')
    rows: list[tuple[str, str]] = []
    for line in result.stdout.splitlines():
        m = line_pat.match(line)
        if not m:
            continue
        parts = _split_preset_name(m.group(1))
        if not parts:
            continue
        platform_, arch, sysroot = parts
        rows.append((f"{platform_}:{arch}:{sysroot}", m.group(2) or ""))
    col = max((len(t) for t, _ in rows), default=0)
    for target, desc in rows:
        print(f"    {target:<{col}}  {desc}")


# ---------------------------------------------------------------------------
# Main entry point
# ---------------------------------------------------------------------------

def main() -> None:
    import argparse

    base_dir = Path(__file__).parent.parent.resolve()
    host = HostInfo.detect()

    # HOST_TOOLCHAIN_TRIPLET must be present in the environment before any
    # cmake preset query runs, because platform preset files include a
    # sub-file whose name is derived from this variable.
    os.environ.setdefault("HOST_TOOLCHAIN_TRIPLET", host.triplet)

    parser = argparse.ArgumentParser(
        prog="cb",
        description="coffeecutie build tool",
        formatter_class=argparse.RawTextHelpFormatter,
        add_help=True,
    )
    # Everything after a literal `--` is forwarded verbatim to the cmake
    # configure step (build commands only), e.g. `build <target> -- -DFOO=bar`.
    cmake_extra_args: list[str] = []
    if "--" in sys.argv:
        idx = sys.argv.index("--")
        cmake_extra_args = sys.argv[idx + 1:]
        sys.argv = sys.argv[:idx]

    # Pre-scan for --dry-run / --list-steps so the flag is accepted anywhere
    # on the command line (before or after the subcommand name).
    _dry_run_flags = {"--dry-run", "--list-steps"}
    dry_run: bool = bool(_dry_run_flags & set(sys.argv[1:]))
    sys.argv = [a for a in sys.argv if a not in _dry_run_flags]

    sub = parser.add_subparsers(dest="command", metavar="<command>")

    # build
    p = sub.add_parser("build", help="Build a target  platform:arch:sysroot[:mode]")
    p.add_argument("target", help="e.g. desktop:x86_64-buildroot-linux-gnu:multi")

    # web-build
    p = sub.add_parser("web-build", help="Build a WebAssembly target")
    p.add_argument("target")

    # xcode-build / ios-build
    for name in ("xcode-build", "ios-build"):
        p = sub.add_parser(name, help="Build an Xcode (macOS/iOS) target")
        p.add_argument("target")

    # android-build
    p = sub.add_parser("android-build", help="Build an Android target")
    p.add_argument("target")

    # windows-build
    p = sub.add_parser("windows-build", help="Build a Windows (MinGW) target")
    p.add_argument("target")

    # console-build
    p = sub.add_parser("console-build", help="Build a console target")
    p.add_argument("target")

    # host-build
    p = sub.add_parser("host-build", help="Build the host tools only")
    p.add_argument(
        "mode", nargs="?", default="rel", choices=["dbg", "rel"],
        help="Build mode: dbg or rel (default: rel)",
    )

    # run
    p = sub.add_parser(
        "run",
        help="Run a natively-supported built target  platform:arch:sysroot[/binary]",
    )
    p.add_argument(
        "target",
        help="e.g. desktop:x86_64-buildroot-linux-gnu:multi/BlamGraphics",
    )
    p.add_argument(
        "--gdb", action="store_true",
        help="Enable system GDB for the run"
    )
    p.add_argument(
        "--valgrind-tool", dest='valgrind_tool', default=None, metavar='VALGRIND_TOOL',
        help="Wrap program in a Valgrind tool (Linux only)"
    )
    p.add_argument(
        "--heaptrack", action="store_true",
        help="Wrap program in heaptrack, writing heaptrack.<binary>.<pid>.zst/gz to the repo root (Linux only)"
    )

    # print-env
    p = sub.add_parser("print-env", help="Print environment variables for a preset")
    p.add_argument("preset")

    # env
    p = sub.add_parser("env", help="Spawn a shell inside a preset environment")
    p.add_argument("target")

    # format
    sub.add_parser("format", help="Format all C++ source files with clang-format")

    # tidy
    p = sub.add_parser("tidy", help="Run clang-tidy on all C++ source files")
    p.add_argument(
        "preset", nargs="?", default=None,
        help="CMake preset (e.g. desktop:x86_64-buildroot-linux-gnu:multi) to locate compile_commands.json",
    )
    p.add_argument(
        "--dir", dest="tidy_dir", default=None, metavar="DIR",
        help="Limit scan to this directory (default: all source dirs)",
    )

    # iwyu
    p = sub.add_parser(
        "iwyu", help="Run include-what-you-use over a target's compile database"
    )
    p.add_argument(
        "target",
        help="Target whose compile_commands.json to use (e.g. desktop:x64-linux:multi)",
    )
    p.add_argument(
        "--dir", dest="iwyu_dir", default=None, metavar="DIR",
        help="Limit scan to source paths containing DIR (default: everything)",
    )
    p.add_argument(
        "--fix", action="store_true",
        help="Apply the suggested edits with fix_includes.py",
    )
    p.add_argument(
        "--headers", action="store_true",
        help="With --fix, allow removing includes from headers (aggressive)",
    )
    p.add_argument("-j", "--jobs", type=int, default=None, help="Parallel jobs")
    p.add_argument(
        "--report", default="iwyu-report.txt", metavar="FILE",
        help="Where to write the ranked report",
    )

    # lint-cmake
    sub.add_parser("lint-cmake", help="Lint CMake files with cmake-format")

    # get-notes
    sub.add_parser(
        "get-notes",
        help="Print TODO/NOTE/WARNING/BUG/FIXME comments from source",
    )

    # type-guards
    sub.add_parser(
        "type-guards",
        help="Find uses of deprecated [u]int[8|16|32|64] types",
    )

    # query-source
    p = sub.add_parser("query-source", help="Search source files with git grep")
    p.add_argument("pattern")

    args = parser.parse_args()
    cmd = args.command

    # --- build commands --------------------------------------------------

    if cmd in (
        "build",
        "web-build",
        "xcode-build",
        "ios-build",
        "android-build",
        "windows-build",
        "console-build",
    ):
        target = TargetSpec.parse(args.target)

        # Subcommand overrides the platform field so that e.g.
        # `cb web-build wasm32:emscripten:...` still routes correctly.
        _platform_override = {
            "web-build": "web",
            "xcode-build": "xcode",
            "ios-build": "ios",
            "android-build": "android",
            "windows-build": "windows",
            "console-build": "console",
        }
        if cmd in _platform_override:
            target.platform = _platform_override[cmd]

        # Core tools required for every build
        check_programs("cmake", "ninja", "vcpkg")

        # Platform-specific tools
        if target.platform == "web":
            # git: emsdk clone; node/nodejs supplied by emsdk itself
            check_programs("git")
        elif target.platform == "android":
            # curl + unzip: SDK download; java: sdkmanager requires a JRE
            check_programs("curl", "unzip", "java")
        elif target.platform in ("xcode", "ios"):
            # xcodebuild: cmake toolchain issues SEND_ERROR if missing
            check_programs("xcodebuild")
        elif target.is_linux:
            # Only require packaging tools when the preset actually enables them
            if get_preset_value(base_dir, target.preset, "GENERATE_APPIMAGE") == "ON":
                check_programs("mksquashfs")
            if get_preset_value(base_dir, target.preset, "GENERATE_FLATPAK") == "ON":
                check_programs("flatpak")
        if target.is_downloadable or "mingw32" in target.architecture:
            # gh: toolchain download via GitHub Releases
            check_programs("gh")

        if not dry_run:
            _enter_build_cgroup()
        plan = build_plan_for(target, host, base_dir, cmake_extra_args)
        plan.execute(dry_run=dry_run)

    elif cmd == "host-build":
        check_programs("cmake", "ninja", "vcpkg")
        host.build_mode = args.mode
        if not dry_run:
            _enter_build_cgroup()
        plan = host_tools_plan(host, base_dir)
        plan.execute(dry_run=dry_run)

    # --- env / introspection commands ------------------------------------

    elif cmd == "run":
        target = TargetSpec.parse(args.target)
        cmd_run(
            target,
            host,
            base_dir,
            cmake_extra_args,
            dry_run,
            use_gdb=args.gdb,
            use_valgrind_tool=args.valgrind_tool,
            use_heaptrack=args.heaptrack)

    elif cmd == "print-env":
        check_programs("cmake")
        preset = args.preset.replace(":", "-")
        cmd_print_env(preset, base_dir)

    elif cmd == "env":
        check_programs("cmake")
        target = TargetSpec.parse(args.target)
        build_dir = base_dir / "multi_build" / target.preset
        build_dir.mkdir(parents=True, exist_ok=True)
        merged_env = _env_for_target(target, host, base_dir)
        print(f"Entering env for preset {target.preset}")
        for k, v in sorted(merged_env.items() - os.environ.items()):
            print(f"  {k}={v}")
        os.chdir(str(build_dir))
        shell = merged_env.get("SHELL", "bash")
        os.execvpe(shell, [shell], merged_env)

    # --- code tool commands ----------------------------------------------

    elif cmd == "format":
        check_programs("curl")
        if not dry_run:
            download_host_tools_plan(host, base_dir).execute()
        clang_format = os.environ.get(
            "CLANG_FORMAT",
            str(base_dir / "multi_build/compilers/bin/clang-format"),
        )
        if dry_run:
            print(f"Would run: {clang_format} -i -style=file <each source file>")
        else:
            for f in _all_source_files(base_dir):
                _banner(f"format: {f.relative_to(base_dir)}")
                subprocess.run([clang_format, "-i", "-style=file", str(f)], check=True)

    elif cmd == "tidy":
        check_programs("curl")
        if not dry_run:
            download_host_tools_plan(host, base_dir).execute()
        clang_tidy = os.environ.get(
            "CLANG_TIDY",
            str(base_dir / "multi_build/compilers/bin/clang-tidy"),
        )
        tidy_cmd = [clang_tidy]
        if args.preset:
            raw_db = base_dir / "multi_build" / args.preset.replace(":", "-") / "compile_commands.json"
            tidy_db_dir = _tidy_compile_db(raw_db)
            tidy_cmd += ["-p", str(tidy_db_dir)]
        scan_root = Path(args.tidy_dir).resolve() if args.tidy_dir else None
        if dry_run:
            p_flag = f" -p {tidy_db_dir}" if args.preset else ""
            dir_flag = f" --dir {scan_root}" if scan_root else ""
            print(f"Would run: {clang_tidy}{p_flag}{dir_flag} <each .cpp source file>")
        else:
            if scan_root:
                source_files = list(scan_root.rglob("*.cpp"))
            else:
                source_files = [f for f in _all_source_files(base_dir) if f.suffix == ".cpp"]
            failures: list[Path] = []
            for f in source_files:
                _banner(f"tidy: {f.relative_to(base_dir)}")
                r = subprocess.run(tidy_cmd + [str(f)])
                if r.returncode != 0:
                    failures.append(f)
            if failures:
                print("\n:: tidy: failed files:")
                for f in failures:
                    print(f"     {f.relative_to(base_dir)}")
                sys.exit(1)

    elif cmd == "iwyu":
        # IWYU is clang-based while the desktop presets build with g++, so the
        # database goes through _tidy_compile_db first (drops the modules flags,
        # adds GCC's implicit include dirs). run_iwyu.py then drops the GCC-only
        # -f/-W flags that clang rejects outright.
        iwyu = os.environ.get("IWYU") or shutil.which("include-what-you-use")
        if not iwyu:
            sys.exit(
                ":: iwyu: include-what-you-use not found on PATH.\n"
                "   Install it (apt install iwyu) or set IWYU=/path/to/binary."
            )
        build_dir = base_dir / "multi_build" / args.target.replace(":", "-")
        raw_db = build_dir / "compile_commands.json"
        if not raw_db.exists():
            sys.exit(
                f":: iwyu: no compile database at {raw_db}\n"
                f"   Build the target first: ./cb build {args.target}"
            )
        driver = base_dir / "toolchain/iwyu/run_iwyu.py"
        iwyu_cmd = [sys.executable, str(driver), "--iwyu", iwyu]
        if args.iwyu_dir:
            iwyu_cmd += ["--filter", args.iwyu_dir]
        if args.jobs:
            iwyu_cmd += ["-j", str(args.jobs)]
        if args.fix:
            iwyu_cmd += ["--fix"]
        if args.headers:
            iwyu_cmd += ["--headers"]
        iwyu_cmd += ["--report", args.report]
        if dry_run:
            print(f"Would run: {' '.join(iwyu_cmd)} -p <filtered copy of {raw_db}>")
        else:
            db_dir = _tidy_compile_db(raw_db)
            _banner(f"iwyu: {args.target}")
            r = subprocess.run(iwyu_cmd + ["-p", str(db_dir)], cwd=str(base_dir))
            sys.exit(r.returncode)

    elif cmd == "lint-cmake":
        check_programs("cmake-format")
        lint_dirs = [
            str(base_dir / d)
            for d in ("examples", "src", "tests", "toolchain", "tools")
        ]
        if dry_run:
            print(f"Would run: cmake-format -i -c .cmake-format {' '.join(lint_dirs)}")
        else:
            print("::group::Linting CMake files")
            subprocess.run(
                ["cmake-format", "-i", "-c", str(base_dir / ".cmake-format")]
                + lint_dirs,
                check=True,
            )
            print("::endgroup::")

    elif cmd == "get-notes":
        check_programs("git")
        subprocess.run(
            [
                "git", "grep", "-E",
                r"(//|/\*)\s?(TODO|NOTE|WARNING|BUG|FIXME)",
            ],
            cwd=str(base_dir),
        )

    elif cmd == "type-guards":
        check_programs("git")
        for f in _all_source_files(base_dir):
            subprocess.run(
                ["git", "grep", "-E", r"(u|)int(8|16|32|64)", str(f), "/dev/null"],
                cwd=str(base_dir),
            )

    elif cmd == "query-source":
        check_programs("git")
        subprocess.run(
            ["git", "grep", "-E", args.pattern],
            cwd=str(base_dir),
        )

    # --- default: help + preset list -------------------------------------

    else:
        print(
            "usage: cb [--dry-run] <command> [args]\n"
            "\nBuild commands:\n"
            "    build               — Build a target: platform:arch:sysroot[:mode]\n"
            "    web-build           — Build a WebAssembly target (Emscripten)\n"
            "    xcode-build         — Build a macOS/iOS target (Xcode)\n"
            "    ios-build           — Alias for xcode-build\n"
            "    android-build       — Build an Android target\n"
            "    windows-build       — Build a Windows target (MinGW)\n"
            "    console-build       — Build a console/embedded target\n"
            "    host-build          — Build host tools only\n"
            "    run                 — Run a natively-supported built target\n"
            "\nAvailable targets:"
        )
        _list_presets(base_dir)
        print(
            "\nUtility commands:\n"
            "    format              — Format C++ source files with clang-format\n"
            "    tidy [preset]       — Run clang-tidy on C++ source files\n"
            "    lint-cmake          — Lint CMake files with cmake-format\n"
            "    get-notes           — Print TODO/NOTE/WARNING/BUG/FIXME from source\n"
            "    type-guards         — Find deprecated [u]int[8|16|32|64] uses\n"
            "    query-source        — Search source files (git grep)\n"
            "    print-env           — Print resolved environment for a preset\n"
            "    env                 — Spawn a shell inside a preset environment\n"
            "\nFlags:\n"
            "    --dry-run, --list-steps\n"
            "                        — Print all steps with commands and env vars\n"
            "                          without executing anything\n"
        )


if __name__ == "__main__":
    main()
