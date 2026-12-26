#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=../lib/retry.sh
source "${SCRIPT_DIR}/../lib/retry.sh"

SRC_URL="https://git.jelius.dev/jelius-sama/nvim-desktop-handler.git"
PLATFORM="forgejo" # forgejo | gitea | github | git

REPO_OUT="$(github repo "$SRC_URL")"

printf '%s\n' "$REPO_OUT" | retry github create
printf '%s\n' "$REPO_OUT" | retry --any push repo --source "$SRC_URL"
printf '%s\n' "$REPO_OUT" | retry push metadata --source "$SRC_URL" --platform "$PLATFORM"
printf '%s\n' "$REPO_OUT" | retry push releases --source "$SRC_URL" --platform "$PLATFORM"
