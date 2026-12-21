#!/usr/bin/env bash
set -euo pipefail

shopt -s nullglob
scripts=(mirrors/*.sh)

if [ ${#scripts[@]} -eq 0 ]; then
  echo "No mirror scripts found in mirrors/"
  exit 0
fi

failed=0

for script in "${scripts[@]}"; do
  echo "==> Running ${script}"
  if ( bash "${script}" ); then
    echo "==> Finished ${script}"
  else
    echo "::error::Failed ${script}"
    failed=1
  fi
done

exit "${failed}"
