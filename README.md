# mirror

Automated one-way mirror of repositories to GitHub. Each repository's branches and tags are pushed to GitHub on a schedule, so GitHub always has a current copy of the source.

## How it works

The workflow in `.github/workflows/mirror.yml` compiles the multi-call C binary (`mirror.c`) against `libcurl` and `cJSON`, symlinks `mirror`, `github`, and `push` into `./bin`, and runs once every 24 hours and on demand. It does two things:

1. **Mirror:** `mirror` runs each script in `mirrors/`. Each script uses the `github` and `push` subcommands (with retry/backoff from `lib/retry.sh`) to create the GitHub repo if it doesn't exist, make a bare clone from source, and push all branches and tags (`--prune`) to GitHub.
2. **Logs:** A second job downloads the log of the mirror job and commits it to `logs/` as `YYYY-MM-DDTHH-MM-SSZ.log`. These commits also keep the repository active, so GitHub doesn't pause scheduled workflows.

Each mirror also sets the GitHub website link (`homepage`) to the source repository. For `forgejo`, `gitea`, and `github` sources, it copies the source description prefixed with `[MIRROR] ` (truncated to 350 characters) and mirrors releases and release artifacts; for plain `git` sources, description syncing is skipped because plain `git` doesn't have repository descriptions (only `homepage` is updated), and release syncing is skipped.

## Configuration

| Name | Type | Purpose |
| --- | --- | --- |
| `MIRROR_PAT` | Secret | Personal access token passed to the runtime step as `GH_PAT` to create repos, push, and update metadata. Needs contents write and repository administration write. |

## Running manually

Go to **Actions → mirror → Run workflow**. Use this to mirror immediately or to test changes.

To build and run locally (requires `gcc`, `libcurl4-openssl-dev`, `libcjson-dev`, `git`, and `git-lfs`):

```bash
mkdir -p ./build ./bin
gcc -Wall -Wextra -O2 -o ./build/mirror mirror.c -lcurl -lcjson
ln -sf "$(pwd)/build/mirror" "$(pwd)/bin/github"
ln -sf "$(pwd)/build/mirror" "$(pwd)/bin/push"
ln -sf "$(pwd)/build/mirror" "$(pwd)/bin/mirror"
export PATH="$(pwd)/bin:$PATH"
GH_PAT=... mirror
```

## Adding a repository

Add a script at `mirrors/<name>.sh`. Every `.sh` file in `mirrors/` is executed by `mirror` via `bash <script>`, so keep shared helpers (such as `lib/retry.sh`) outside `mirrors/`.

### Script conventions

- Start with `#!/usr/bin/env bash` and `set -euo pipefail`.
- Source `../lib/retry.sh` relative to `BASH_SOURCE[0]` so scripts work regardless of the caller's working directory.
- Use `retry` for API commands (`github create`, `push metadata`), which exit `75` on transient errors and `1` on permanent errors.
- Use `retry --any` for `push repo`, since `git` failures are reported as exit `1`. Run `github create` first so a missing `GH_PAT` fails fast instead of being retried.
- Avoid printing secrets—all workflow logs are committed to a public repository.

### Subcommand reference

| Command | Usage | Requires `GH_PAT` | Exit codes |
| --- | --- | --- | --- |
| `github repo` | `github repo <source_url> [--user USER] [--project PROJECT]` | No | `0` ok, `1` error |
| `github create` | `github create [--user USER] [--repo REPO] [--private]` | Yes | `0` ok/exists, `1` permanent, `75` transient |
| `push repo` | `push repo --source <source_url> [--dest DEST_URL] [--repo REPO]` | Yes (for `https://github.com/` destinations without URL credentials) | `0` ok, `1` error |
| `push metadata` | `push metadata --source <source_url> --platform <forgejo\|gitea\|github\|git> [--user USER] [--repo REPO]` | Yes | `0` ok, `1` permanent, `75` transient |
| `push releases` | `push releases --source <source_url> --platform <forgejo\|gitea\|github\|git> [--user USER] [--repo REPO]` | Yes (except `git`) | `0` ok, `1` permanent, `75` transient |

All commands accept `--flag value` and `--flag=value`. Option aliases: `--source` (positional on `github repo`, `push repo`, `push metadata`), `--repo` / `--repository` / `--project`, and `--dest` / `--destination`.

#### `github repo` output format

Parses `<source_url>` (`scheme://domain/user/repo.git`; trailing `/` and `.git` are stripped, and nested paths use the last two segments). Rejects empty segments, `.` / `..`, ASCII control characters (`<= 0x20`, `0x7F`), and `/ \ ? # @ %`.

Outputs a token-free Bash associative-array block (capped at `1024` bytes after escaping `\`, `"`, `$`, and `` ` ``):

```bash
[user]="<user>"
[repository]="<repo>"
[destination]="https://github.com/<user>/<repo>.git"
```

`github create`, `push repo`, and `push metadata` automatically read any missing `user`, `repository`, or `destination` values from these `[key]="value"` lines on `stdin`.

#### Platform metadata behavior (`push metadata`)

| `--platform` | Source API request | Fields PATCHed to GitHub |
| --- | --- | --- |
| `forgejo`, `gitea` | `GET <origin>/api/v1/repos/<src_user>/<src_repo>` (unauthenticated; `GH_PAT` is not sent) | `description` (`"[MIRROR] " + desc`, truncated to 350 UTF-8 code points) and `homepage` (`<source_url>`) |
| `github` | `GET https://api.github.com/repos/<src_user>/<src_repo>` (with `GH_PAT`) | Same as above |
| `git` | None (plain `git` does not have repository descriptions) | `homepage` (`<source_url>`) only |

#### Release syncing (`push releases`)

- **`forgejo` / `gitea`:** Paginates `GET <origin>/api/v1/repos/<src_user>/<src_repo>/releases?page=N&limit=50` unauthenticated (only published releases/prereleases are visible).
- **`github`:** Paginates `GET [https://api.github.com/repos/](https://api.github.com/repos/)<src_user>/<src_repo>/releases?page=N&per_page=100` (with `GH_PAT`), paginating `/releases/<id>/assets` as well when a release has 100 or more assets. Asset downloads use the GitHub API asset URL with `Accept: application/octet-stream` so private source repos work.
- **`git`:** Skipped with exit `0` (plain `git` does not have releases).
- **Matching & ordering:** Releases are matched by `tag_name` and created oldest-to-newest. Missing releases are `POST`ed; existing releases are `PATCH`ed only when `name`, `body`, `prerelease`, or `draft` differs.
- **Streaming & asset deduplication:** Assets are streamed one at a time via an immediately unlinked temp file (with stall-based timeouts instead of a 60-second wall-clock cap). Uploads pass both `name` and `label` as the URL-encoded source filename so subsequent runs match by `label` first (avoiding re-uploads when GitHub normalizes `name`), falling back to `name` when `label` is empty. Matching assets with equal byte size are skipped; on size mismatch, the replacement is downloaded before `DELETE`ing the stale GitHub asset. Assets `>= 2 GiB` are warned and skipped.
- **Additive by default:** Deleted source releases and assets are not pruned from GitHub.

#### Retry helper (`lib/retry.sh`)

`retry [--any] <command> [args...]`

- Retries up to 3 total attempts with exponential backoff (`2s`, then `4s`).
- Default mode retries only exit code `75`; `--any` retries any non-zero exit code.
- Buffers `stdin` when redirected or piped and replays it on every attempt, so `printf '%s\n' "$REPO_OUT" | retry ...` and `retry ... <<< "$REPO_OUT"` work safely across retries.

#### Exit codes

| Code | Meaning |
| --- | --- |
| `0` | Success (including repo already existing on GitHub) |
| `1` | Permanent error (bad args, invalid URL/segment, missing `GH_PAT`, output > 1024 bytes, JSON parse error, non-retryable HTTP status such as `401`/`403`/`404`/`422`, or `git` failure) |
| `75` | Transient network or HTTP error (`408`, `429`, `5xx`, or retryable `libcurl` error) |

### Example (`mirrors/jellium.sh`)

```bash
#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# shellcheck source=../lib/retry.sh
source "${SCRIPT_DIR}/../lib/retry.sh"

SRC_URL="https://git.jelius.dev/jelius-sama/jellium.git"
PLATFORM="forgejo" # forgejo | gitea | github | git

REPO_OUT="$(github repo "$SRC_URL")"

printf '%s\n' "$REPO_OUT" | retry github create
printf '%s\n' "$REPO_OUT" | retry --any push repo --source "$SRC_URL"
printf '%s\n' "$REPO_OUT" | retry push metadata --source "$SRC_URL" --platform "$PLATFORM"
```

Common variations:

- **Different target owner or repo name:** pass overrides to `github repo`:
  ```bash
  REPO_OUT="$(github repo "$SRC_URL" --user my-org --project custom-name)"
  ```
- **Private destination repo:** pass `--private` to `github create`:
  ```bash
  printf '%s\n' "$REPO_OUT" | retry github create --private
  ```
- **Plain `git` source (no description sync):** set `PLATFORM="git"`.

## Notes

- Logs are committed to a public repository, so avoid printing sensitive values in the mirror scripts.
- `github repo` emits a token-free destination URL (capped at 1024 bytes), and `push repo` passes `GH_PAT` to `git push` via `http.https://github.com/.extraheader` environment configuration rather than embedding it in the remote URL or command-line arguments.
- API subcommands exit `75` on transient network or HTTP errors (`408`, `429`, `5xx`), allowing `lib/retry.sh` to retry them with backoff while failing fast on permanent errors (exit `1`).
