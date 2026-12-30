---
synopsis: Git LFS fetches use `.lfsconfig` and `remote.origin.lfsurl`
prs: [16943]
---

Fetching a Git repository with `lfs = true` now finds the LFS server the same way `git lfs` does, including from the `.lfsconfig` file of the repository and from `remote.origin.lfsurl`.
This makes it possible to fetch repositories whose LFS objects are not stored on the Git host.
