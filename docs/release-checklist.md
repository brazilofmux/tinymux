# Release checklist

The steps that worked for 2.13.0.17, 2.13.0.18, 2.14.0.12 and 2.14.0.13. It is a
reminder, not a set of gates: skip what does not apply.

The work is spread over four places: the Mac (GitHub, GPG, tags), a Linux machine
(Unix packages), a Windows machine (Windows packages), and the builder that makes
the FTP container. **Stephen** does everything that needs a passphrase.

| | 2.13 | 2.14 (ALPHA) |
|---|---|---|
| Branch | `release/2.13` | `master` |
| Version and date | `mux/src/_build.h` | `mux/include/_build.h` |
| Place on the FTP site | top of `tinymux-2.13` | `tinymux-2.14/alpha/<build>` |

## 1. Prepare

- [ ] Both versions: does a fix in one show a bug that the other still has? Then
      release both on the same day.
- [ ] `_build.h`: version and date.
- [ ] `dounix.sh` and `dowin32.sh`: `OLD_BUILD` and `NEW_BUILD`.
- [ ] 2.14: the package name in `mux/readme.txt`.
- [ ] `mux/CHANGES.md`: an entry with the version and the date.
- [ ] Tests, on macOS, Linux and Windows:
  - 2.14: `make test` with `--enable-jit --enable-stubslave`, and with neither.
  - 2.13: in `testcases`, `./tools/Makesmoke`, `./tools/Smoke` and
    `./tools/ServerChecks`.
  - `ServerChecks` and the smoke tests with ASan and UBSan, after changes to
    memory or the network.
- [ ] Merge on GitHub. Note the commit: everything below is built from it.
- [ ] Draft the announcement now, not at the end.

CHANGES and the commits describe security fixes. Merge those on the day that the
packages come out.

## 2. Unix packages (Linux, GNU tar)

- [ ] A clean clone of the merged commit.
- [ ] Unpack the previous release next to `dounix.sh` as `mux2.13_<old>` or
      `mux2.14_<old>`.
- [ ] `./dounix.sh`
- [ ] Test what came out, not the tree:
  - The previous release with the patch is the same as the new tarball
    (`diff -r`).
  - Both build **without the autotools**: put failing `autoconf`, `autoheader`,
    `automake`, `aclocal` and `ragel` first in `PATH`. Wrong file times in a
    tarball only show this way.
  - 2.14: build it with `--enable-jit`, and check that `mux/game/bin` has
    `softlib.rv64`. Without that file the JIT is silently off.
  - Smoke tests and `ServerChecks` on that build, with `testcases` from the clone.

If binary files changed, `dounix.sh` of 2.14 also writes a `.blobs.tar.gz` and an
`.APPLY.txt`. Otherwise they are absent, and the announcement must not name them.

## 3. Windows packages (Git Bash)

- [ ] Build the same commit, Release, x64. Run the smoke tests and `ServerChecks`.
- [ ] **Stephen:** Authenticode signatures on the programs and `graft.exe`, with
      `win32/dosign213.bat` (2.13) or the local `win32/dosign214.bat` (2.14, not
      in the repository). This comes **before** packaging.
- [ ] `./dowin32.sh`. The patches are
      [graft](https://github.com/brazilofmux/graft) packages and update from the
      two previous builds.
- [ ] Test: update both previous builds and compare them with the full package.
      Start the full game and an updated one.

## 4. Sign and place

- [ ] Put the packages in the FTP repository. 2.13: move the previous release to
      `released/<build>`.
- [ ] Check every `.sha256`.
- [ ] Put the SHA256 values in the announcement. Check that it names every
      package, and the right old versions for each patch.
- [ ] **Stephen:** a GPG signature (`.asc`) for each package, and a clearsigned
      announcement.
- [ ] **Stephen:** the tags, from a real terminal. Without `-u`, git may not find
      the key.

```
export GPG_TTY=$(tty)
gpg -u <key> --armor --detach-sign <package>
gpg -u <key> --clearsign announce-<version>.txt
git tag -s -u <key> -m "TinyMUX <version>" Build-<version> <commit>
git push origin Build-<version>
```

- [ ] Verify all signatures, and that the tags name the commit that was built.
- [ ] Commit and push the FTP repository.

## 5. Publish

- [ ] Run the builder. When its builds have finished, run its manifest step.
- [ ] **Stephen:** pull the new container on the FTP host and restart `ftp`.
- [ ] Download every public file. Check the signatures, and check the checksums
      against the signed announcement.
- [ ] **Stephen:** post the announcement.
- [ ] Answer the issues that the release fixes.
- [ ] Remove the test copies and the finished branches.
