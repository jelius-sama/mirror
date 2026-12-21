#!/usr/bin/env bash
set -euo pipefail

: "${GH_PAT:?GH_PAT must be set}"

GH_OWNER="jelius-sama"
REPO_NAME="jellium"

SRC_URL="https://git.jelius.dev/${GH_OWNER}/${REPO_NAME}.git"
DST_URL="https://x-access-token:${GH_PAT}@github.com/${GH_OWNER}/${REPO_NAME}.git"

HTTP_STATUS=$(curl -s -o /dev/null -w "%{http_code}" \
  -H "Authorization: Bearer ${GH_PAT}" \
  -H "Accept: application/vnd.github+json" \
  "https://api.github.com/repos/${GH_OWNER}/${REPO_NAME}")

if [ "${HTTP_STATUS}" -eq 404 ]; then
  echo "Repository ${GH_OWNER}/${REPO_NAME} not found on GitHub. Creating it..."
  curl -fsSL -X POST \
    -H "Authorization: Bearer ${GH_PAT}" \
    -H "Accept: application/vnd.github+json" \
    -H "Content-Type: application/json" \
    "https://api.github.com/user/repos" \
    -d "{\"name\":\"${REPO_NAME}\",\"private\":false}" > /dev/null
elif [ "${HTTP_STATUS}" -ne 200 ]; then
  echo "Unexpected GitHub API status (${HTTP_STATUS}) checking ${GH_OWNER}/${REPO_NAME}"
  exit 1
fi

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

git clone --bare "${SRC_URL}" "${TMP_DIR}/${REPO_NAME}.git"
git -C "${TMP_DIR}/${REPO_NAME}.git" push --prune "${DST_URL}" \
  "+refs/heads/*:refs/heads/*" \
  "+refs/tags/*:refs/tags/*"

if [ "${SYNC_DESCRIPTION:-true}" = "true" ]; then
  DESC=$(curl -fsSL "https://git.jelius.dev/api/v1/repos/${GH_OWNER}/${REPO_NAME}" \
  | jq -r '("[MIRROR] " + (.description // "")) | .[0:350]')
  PAYLOAD=$(jq -n --arg d "$DESC" --arg h "$SRC_URL" '{description: $d, homepage: $h}')
  curl -fsSL -X PATCH \
    -H "Authorization: Bearer ${GH_PAT}" \
    -H "Accept: application/vnd.github+json" \
    -H "Content-Type: application/json" \
    "https://api.github.com/repos/${GH_OWNER}/${REPO_NAME}" \
    -d "$PAYLOAD" > /dev/null
  echo "Description synced!"
fi
