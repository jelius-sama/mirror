# shellcheck shell=bash

retry() {
  local retry_all=0
  if [ "${1:-}" = "--any" ]; then
    retry_all=1
    shift
  fi

  if [ "$#" -eq 0 ]; then
    echo "usage: retry [--any] <command> [args...]" >&2
    return 1
  fi

  local stdin_buf=""
  if [ ! -t 0 ]; then
    IFS= read -r -d '' stdin_buf || true
  fi

  local max_attempts=3
  local delay=2
  local attempt=1
  local rc=0

  while true; do
    if [ -n "$stdin_buf" ]; then
      if "$@" <<< "$stdin_buf"; then
        return 0
      else
        rc=$?
      fi
    elif "$@"; then
      return 0
    else
      rc=$?
    fi

    if [ "$retry_all" -eq 0 ] && [ "$rc" -ne 75 ]; then
      return "$rc"
    fi
    if [ "$attempt" -ge "$max_attempts" ]; then
      return "$rc"
    fi

    echo "Command failed (exit ${rc}); retrying in ${delay}s (${attempt}/${max_attempts})..." >&2
    sleep "$delay"
    attempt=$((attempt + 1))
    delay=$((delay * 2))
  done
}
