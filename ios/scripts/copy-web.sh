#!/bin/sh
# Xcode build phase: copies ../web/sombrero.html (the same page used in Chrome) into the app.
set -e
SRC="${SRCROOT}/../web/sombrero.html"
DEST="${TARGET_BUILD_DIR}/${UNLOCALIZED_RESOURCES_FOLDER_PATH}/www"
if [ ! -f "$SRC" ]; then
  echo "error: $SRC not found. Keep the ios and web folders side by side"; exit 1
fi
mkdir -p "$DEST"
cp "$SRC" "$DEST/index.html"
