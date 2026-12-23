# Arch packaging (local, AUR-ready)

`PKGBUILD` builds `atlas-find` 0.5.0 from the deterministic source tarball
`atlas-find-0.5.0.tar.gz` (kept out of git; regenerate from the project tree).

Validate locally from a temporary copy so makepkg's `src/` build directory cannot
collide with the project's `src/` directory:

```sh
mkdir -p /tmp/af-pkg
cp packaging/aur/PKGBUILD packaging/aur/atlas-find-0.5.0.tar.gz /tmp/af-pkg/
cd /tmp/af-pkg
makepkg -f
```

Expected package contents: `/usr/bin/atlas-find`,
`/usr/share/man/man1/atlas-find.1`, and
`/usr/share/licenses/atlas-find/LICENSE`.

AUR upload is currently blocked on the maintainer's AUR account issue. Once the
GitHub repository is published, either upload the tarball with the PKGBUILD or
switch `source` in the PKGBUILD to the GitHub tag archive URL and update
`sha256sums` with `makepkg -g`.
