#!/usr/bin/env bash
# VitaLegacy: writes vita3k/cloud_sync/src/drive_config.local.h from GDRIVE_CLIENT_ID and
# GDRIVE_CLIENT_SECRET (the repository secrets). Without them the build has no cloud saves.
set -euo pipefail

out="vita3k/cloud_sync/src/drive_config.local.h"

if [ -z "${GDRIVE_CLIENT_ID:-}" ] || [ -z "${GDRIVE_CLIENT_SECRET:-}" ]; then
    echo "Google Drive secrets not set: building without cloud saves"
    exit 0
fi

case "$GDRIVE_CLIENT_ID$GDRIVE_CLIENT_SECRET" in
    *'"'* | *'\'* | *$'\n'*)
        echo "Google Drive secrets contain invalid characters" >&2
        exit 1
        ;;
esac

{
    echo '#pragma once'
    printf '#define GOOGLE_CLIENT_ID_DESKTOP "%s"\n' "$GDRIVE_CLIENT_ID"
    printf '#define GOOGLE_CLIENT_SECRET_DESKTOP "%s"\n' "$GDRIVE_CLIENT_SECRET"
} > "$out"
echo "Google Drive config written"
