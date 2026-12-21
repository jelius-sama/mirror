#!/usr/bin/env bash
set -euo pipefail

SRC_URL="https://git.jelius.dev/jelius-sama/jellium.git"
PLATFORM="forgejo"
REPO_OUT="$(github repo "$SRC_URL")"

printf '%s\n' "$REPO_OUT" | github create
printf '%s\n' "$REPO_OUT" | push repo --source "$SRC_URL"
printf '%s\n' "$REPO_OUT" | push metadata --source "$SRC_URL" --platform forgejo
