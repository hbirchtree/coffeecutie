#!/usr/bin/env bash
# Packs the release artifacts into <site>/downloads and writes <site>/artifacts.json listing them.
# Usage: package_downloads.sh <artifacts dir> <site dir> <run artifacts json from the API>
set -euo pipefail

ARTIFACTS="$(realpath "$1")"
SITE="$(realpath "$2")"
RUN_ARTIFACTS="$(realpath "$3")"
DOWNLOADS="$SITE/downloads"
STAGING="$(mktemp -d)"
chmod 755 "$STAGING"
trap 'rm -rf "$STAGING"' EXIT

mkdir -p "$DOWNLOADS"

# Copies each match of a glob into the staging dir, returns false if none matched
stage() {
    local found=1
    for f in "$@"; do
        [[ -e "$f" ]] || continue
        cp -r "$f" "$STAGING/"
        found=0
    done
    return $found
}

# Everything except the shared libraries, which the packaged builds carry themselves
stage_all_but_lib() {
    local src="$1"
    if [[ -f "$src/apps.tar" ]]; then
        tar -xf "$src/apps.tar" -C "$STAGING"
    fi
    find "$src" -mindepth 1 -maxdepth 1 ! -name lib ! -name apps.tar -exec cp -r {} "$STAGING/" \;
}

for dir in "$ARTIFACTS"/*/; do
    dir="${dir%/}"
    name="$(basename "$dir")"
    rm -rf "${STAGING:?}"/*
    case "$name" in
    *-vcpkg-logs)
        continue
        ;;
    android*)
        stage "$dir"/packaged/android-apk/*.apk || { echo "::warning::$name has no APK"; continue; }
        ;;
    beaglebone*)
        stage "$dir"/packaged/linux-appdir/*.AppDir || stage_all_but_lib "$dir"
        ;;
    desktop*)
        stage "$dir"/packaged/linux-flatpak/*.flatpak || stage_all_but_lib "$dir"
        ;;
    webrtc-gateway*)
        stage "$dir"/*
        chmod +x "$STAGING"/gateway
        ;;
    *)
        continue
        ;;
    esac
    # Artifact uploads drop the executable bit
    for appdir in "$STAGING"/*.AppDir; do
        if [[ -d "$appdir" ]]; then
            find "$appdir" -maxdepth 1 -type f ! -name '*.*' -exec chmod +x {} +
        fi
    done
    tar -C "$STAGING" -Jcf "$DOWNLOADS/$name.tar.xz" .
done

du -h "$DOWNLOADS"/*

# Only list what was packed, with the size of the download rather than the CI artifact
sizes="$(for f in "$DOWNLOADS"/*.tar.xz; do
    jq -n --arg name "$(basename "$f" .tar.xz)" --argjson size "$(stat -c %s "$f")" '{($name): $size}'
done | jq -s 'add // {}')"
jq --argjson sizes "$sizes" '
    [.[] | select(.name | in($sizes))
         | .size_in_bytes = $sizes[.name]
         | .download_url = "downloads/\(.name).tar.xz"]
    | {total_count: length, artifacts: .}' "$RUN_ARTIFACTS" > "$SITE/artifacts.json"
