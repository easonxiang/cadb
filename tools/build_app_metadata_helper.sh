#!/bin/sh
set -eu

if [ "${ANDROID_SDK_ROOT:-}" = "" ]; then
    echo "ANDROID_SDK_ROOT must point to an Android SDK" >&2
    exit 2
fi

ANDROID_API=${ANDROID_API:-35}
ANDROID_BUILD_TOOLS=${ANDROID_BUILD_TOOLS:-36.0.0}
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT HUP INT TERM

ANDROID_JAR="$ANDROID_SDK_ROOT/platforms/android-$ANDROID_API/android.jar"
D8="$ANDROID_SDK_ROOT/build-tools/$ANDROID_BUILD_TOOLS/d8"
if [ ! -f "$ANDROID_JAR" ] || [ ! -x "$D8" ]; then
    echo "Android platform or d8 not found for API $ANDROID_API / build-tools $ANDROID_BUILD_TOOLS" >&2
    exit 2
fi

mkdir -p "$WORK/classes" "$WORK/dex"
javac -source 8 -target 8 -bootclasspath "$ANDROID_JAR" \
    -d "$WORK/classes" "$ROOT/prototypes/app_metadata/BatchMain.java"
find "$WORK/classes" -name '*.class' -print > "$WORK/classes.list"
# d8 accepts a whitespace-separated argument list; SDK temp paths must not
# contain whitespace for this small regeneration helper.
if grep -q '[[:space:]]' "$WORK/classes.list"; then
    echo "Whitespace in build path is unsupported by this helper script" >&2
    exit 2
fi
set --
while IFS= read -r class_file; do
    set -- "$@" "$class_file"
done < "$WORK/classes.list"
"$D8" --min-api 19 --lib "$ANDROID_JAR" --output "$WORK/dex" "$@"
python3 "$ROOT/tools/embed_dex.py" "$WORK/dex/classes.dex" \
    "$ROOT/src/cadb_app_metadata_helper_dex.h"
