# Arch packaging (local, AUR-ready)

`PKGBUILD` builds `atfind` 0.6.0 from the deterministic source tarball
`atfind-0.6.0.tar.gz` (kept out of git; regenerate from the project tree).

Validate locally from a temporary copy so makepkg's `src/` build directory cannot
collide with the project's `src/` directory:

```sh
mkdir -p /tmp/af-pkg
cp packaging/aur/PKGBUILD packaging/aur/atfind-0.6.0.tar.gz /tmp/af-pkg/
cd /tmp/af-pkg
makepkg -f
```

Expected package contents: `/usr/bin/atfind`,
`/usr/share/man/man1/atfind.1`, `/usr/share/licenses/atfind/LICENSE`, and
user timer units `/usr/lib/systemd/user/atfind-refresh.{service,timer}`.

AUR upload is currently blocked on the maintainer's AUR account issue. Once the
GitHub repository is published, either upload the tarball with the PKGBUILD or
switch `source` in the PKGBUILD to the GitHub tag archive URL and update
`sha256sums` with `makepkg -g`.

The packaged timer units use `/usr/bin/atfind`; enable with
`systemctl --user enable --now atfind-refresh.timer` (optional, runs
`atfind --refresh --quiet` every 15 minutes at idle I/O priority).
