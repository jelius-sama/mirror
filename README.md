# mirror

Automated one-way mirror of repositories to GitHub. Each repository's branches and tags are pushed to GitHub on a schedule, so GitHub always has a current copy of the source.

## How it works

The workflow in `.github/workflows/mirror.yml` runs once every 24 hours and on demand. It does two things:

1. **Mirror:** `mirror.sh` runs each script in `mirrors/`. For each repository, it creates the GitHub repo if it doesn't exist, makes a bare clone from source, and pushes all branches and tags to GitHub.
2. **Logs:** A second job downloads the log of the mirror job and commits it to `logs/` as `YYYY-MM-DDTHH-MM-SSZ.log`. These commits also keep the repository active, so GitHub doesn't pause scheduled workflows.

Each mirror also copies the source description to the GitHub repo, prefixed with `[MIRROR]`, and sets the GitHub website link to the original repository.

## Configuration

| Name | Type | Purpose |
| --- | --- | --- |
| `GH_PAT` | Secret | Personal access token used to create repos, push, and update metadata. Needs contents write and repository administration write. |

## Running manually

Go to **Actions → mirror → Run workflow**. Use this to mirror immediately or to test changes.

## Adding a repository

1. Create `mirrors/<name>.sh` based on `mirrors/jellium.sh`, changing the owner and repository name.

## Notes

- Logs are committed to a public repository, so avoid printing sensitive values in the mirror scripts.
