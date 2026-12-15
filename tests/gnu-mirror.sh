#!/bin/bash
# Run the regular build with an unreachable GNU server and fresh downloads.
set -euo pipefail
repo=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
mkdir "$work/bin"
cat > "$work/bin/curl" <<'CURL'
#!/bin/bash
for arg in "$@"; do
    case $arg in
        https://ftp.gnu.org/*) exit 28 ;;
    esac
done
exec /usr/bin/curl "$@"
CURL
chmod +x "$work/bin/curl"
git -C "$repo" archive HEAD | tar -xf - -C "$work"
cp "$repo/build_dash.sh" "$work/"
PATH="$work/bin:$PATH" bash "$work/build_dash.sh"
