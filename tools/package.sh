#!/bin/bash
# Package Marswalk (Mac, Shipping) and install it to ~/Applications/Marswalk/Marswalk.app, which tools/serve.sh runs.
#   tools/package.sh            build, cook, stage, install
# Cooking is heavy: on a 16 GB Mac it makes a live tools/serve.sh stream stutter while it runs.
set -e
export DEVELOPER_DIR="${DEVELOPER_DIR:-/Volumes/Transend/Apps/Xcode.app/Contents/Developer}"
UE="${UE:-/Volumes/Transend/Apps/UE_5.8}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DEST="${DEST:-$HOME/Applications/Marswalk}"
LOG="$ROOT/.scratch/package.log"
mkdir -p "$ROOT/.scratch"

# The mission reads these at runtime (Source/Marswalk/MarswalkMission.cpp, FSite::Load).
SITE="$ROOT/Marswalk/Content/SiteData"
mkdir -p "$SITE/photos"
cp "$ROOT"/data/site/{route.csv,stops.csv,route_stats.json,conditions.json,site.json} "$SITE/"
cp "$ROOT/data/site/photos/photos.csv" "$SITE/photos/"

"$UE/Engine/Build/BatchFiles/RunUAT.sh" BuildCookRun -project="$ROOT/Marswalk/Marswalk.uproject" \
  -platform=Mac -clientconfig=Shipping -build -cook -stage -pak -nop4 -utf8output -unattended -nocompileeditor > "$LOG" 2>&1 \
  || { tail -40 "$LOG"; echo "package failed, full log: $LOG"; exit 1; }

# -archive copies the code-only .app on Mac; the staged one has the paks and SiteData inside.
APP="$ROOT/Marswalk/Saved/StagedBuilds/Mac/Marswalk-Mac-Shipping.app"
[ -f "$APP/Contents/UE/Marswalk/Content/SiteData/route.csv" ] || { echo "staged app has no SiteData: $APP"; exit 1; }
mkdir -p "$DEST"
rm -rf "$DEST/Marswalk.app.new"
ditto "$APP" "$DEST/Marswalk.app.new"
rm -rf "$DEST/Marswalk.app" && mv "$DEST/Marswalk.app.new" "$DEST/Marswalk.app"
du -sh "$DEST/Marswalk.app"
echo "installed $DEST/Marswalk.app"
