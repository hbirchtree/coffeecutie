#!/bin/sh
# pkg-config that takes the sysroot prefix back off paths living outside the sysroot.
# PKG_CONFIG_SYSROOT_DIR is meant for the sysroot's own .pc files, but pkg-config
# also prefixes vcpkg_installed's, whose paths are already absolute host paths.

set -f
out=$(pkg-config "$@") || exit $?
sysroot=${PKG_CONFIG_SYSROOT_DIR%/}
if [ -z "$sysroot" ]; then
    [ -n "$out" ] && printf '%s\n' "$out"
    exit 0
fi

result=""
for word in $out; do
    flag=""
    path=$word
    case $word in
    -I* | -L*)
        flag=$(printf '%s' "$word" | cut -c1-2)
        path=${word#??}
        ;;
    esac
    case $path in
    "$sysroot"/*)
        host=${path#"$sysroot"}
        if [ ! -e "$path" ] && [ -e "$host" ]; then
            path=$host
        fi
        ;;
    esac
    result="$result${result:+ }$flag$path"
done
[ -n "$result" ] && printf '%s\n' "$result"
exit 0
