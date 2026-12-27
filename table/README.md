# The table of versions

`auxid new`, `auxid add package`, `auxid packages` and `auxid update` read one hosted table. It says which versions of libauxid were tested with which version of `auxid`, and which packages there are. So a new libauxid or a new package needs a new table, and no new release of `auxid`.

- `versions.toml` is the source of the first part. `[tools]` has, for each `auxid`, the versions of libauxid that it supports, with the newest first
- `../packages/` is the source of the second part
- `signers.pub` has the public keys that can sign. They are built into `auxid`. As long as it has none, nothing is looked up

The signed table is the file `auxid.table` on the branch `table` of this repository. `auxid` fetches it with git.

## What it protects from

- Without a good signature, a table is not used. So who can write to the repository, but does not have the private key, cannot offer other code
- The table has the SHA-256 of all files of every version, and what is downloaded is compared with it
- Every table has a larger `serial` than the one before. `auxid` refuses one that is older than what it has seen, or than what it was built with. A computer that has never seen the newer one cannot know that there is one
- `auxid build` and `auxid validate` never look it up. If a package is newer than the release of `auxid`, the project keeps the table in `packages/auxid.table`, and it is checked there in the same way
- If the table cannot be fetched, the last good one is used, or what came with the release. A project keeps its versions until somebody runs `auxid update`

## Changing it

This needs macOS or Linux, because the `ssh-keygen` of Windows hangs when it checks a signature. `auxid` does not use it: it checks signatures itself.

1. Test each supported `auxid` with the new libauxid: `gh workflow run ci.yaml -R auxid-org/auxid-cli --ref v0.15.4 -f libauxid=<commit>`. The validator knows much about libauxid, so a version goes into `[tools]` only if everything passes. If it does not, the new libauxid needs new tools
2. Change `versions.toml` or `../packages/`, and make `serial` larger
3. Run `python3 tools/hash_packages.py`, which writes the hashes. Commit that
4. Run `python3 tools/table.py sign <private key>`. It shows what changes before it asks for the password
5. Run `python3 tools/table.py publish`

## Keys

A key is made with `ssh-keygen -t ed25519 -C auxid-table -f <file>`, with a password. The private key is never in a repository, in CI or with an agent. A second key that is kept somewhere else helps if the first one is lost: a table needs only one of them. To replace a key, a release of `auxid` has to bring the new one. Older releases then keep what they have.
