# Arch packaging (AUR-ready)

`PKGBUILD` builds `atfind` 0.7.1 from the published GitHub tag archive
`v0.7.1` and verifies it with a pinned SHA-256 in `sha256sums` (no local
tarball and no `SKIP`). The archive extracts to `AT-Find-0.7.1/`.

Validate locally from a temporary copy so makepkg's `src/` build directory cannot
collide with the project's `src/` directory:

```sh
mkdir -p /tmp/af-pkg
cp packaging/aur/PKGBUILD /tmp/af-pkg/
cd /tmp/af-pkg
makepkg -f
```

Expected package contents: `/usr/bin/atfind`,
`/usr/share/man/man1/atfind.1`, `/usr/share/licenses/atfind/LICENSE`, and
user timer units `/usr/lib/systemd/user/atfind-refresh.{service,timer}`.

AUR upload is currently blocked on the maintainer's AUR account issue. Once
resolved, upload `PKGBUILD` plus `.SRCINFO` (`makepkg --printsrcinfo > .SRCINFO`).
For a new release, bump `pkgver` and refresh `sha256sums` from the new tag
archive with `updpkgsums` or `makepkg -g`.

The packaged timer units use `/usr/bin/atfind` but are **not** enabled during
installation; the timer stays opt-in. Enable it explicitly with
`systemctl --user enable --now atfind-refresh.timer` (runs
`atfind --refresh --quiet` every 15 minutes at idle I/O priority).
