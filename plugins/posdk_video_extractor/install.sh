#!/bin/sh
set -eu
umask 077

[ "${1:-}" = "--non-interactive" ] || { echo "expected --non-interactive" >&2; exit 64; }
[ "${2:-}" = "--report" ] || { echo "expected --report <path>" >&2; exit 64; }
[ -n "${3:-}" ] || { echo "missing installer report path" >&2; exit 64; }
[ "${POSDK_INSTALL_PROTOCOL:-}" = "posdk.package-install.v1" ] || { echo "unsupported PoSDK installer protocol" >&2; exit 64; }
[ "$3" = "${POSDK_INSTALL_REPORT:-}" ] || { echo "report does not match POSDK_INSTALL_REPORT" >&2; exit 64; }

: "${POSDK_PACKAGE_ROOT:?}"
: "${POSDK_INSTALL_STATE_ROOT:?}"
: "${POSDK_PLUGIN_ID:?}"
: "${POSDK_PLUGIN_TYPE:?}"
: "${POSDK_PLUGIN_VERSION:?}"
: "${POSDK_TARGET_SYSTEM:?}"
: "${POSDK_TARGET_ARCH:?}"
[ "$POSDK_PLUGIN_ID" = "posdk_video_extractor" ] || { echo "plugin identity mismatch" >&2; exit 65; }
[ "$POSDK_PLUGIN_TYPE" = "method" ] || { echo "plugin type mismatch" >&2; exit 65; }

# Install this target's pinned dependencies here. The signed package may carry
# optional bootstrap material below "$POSDK_PACKAGE_ROOT/deps". Homebrew and
# user-local builds may run directly. Set privilege="administrator" in
# posdk-installer.json when apt/dnf or another system installer needs the OS
# authorization dialog. Never read, print, or persist an administrator password.

mkdir -p "$POSDK_INSTALL_STATE_ROOT"
printf '{"schema_version":1,"status":"ok","plugin_id":"%s","system":"%s","architecture":"%s","dependencies":[],"bindings":[]}
'   "$POSDK_PLUGIN_ID" "$POSDK_TARGET_SYSTEM" "$POSDK_TARGET_ARCH"   > "$POSDK_INSTALL_REPORT"
