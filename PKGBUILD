# Maintainer: wshift contributors
# Builds the local checkout. Run `makepkg -si` from this directory.
# For an AUR/release package, replace the empty source array with the
# published tarball and add its checksum.
pkgname=wshift
pkgver=1.1.0
pkgrel=1
pkgdesc="Native Night Light for Hyprland using hyprland-ctm-control-v1"
arch=('x86_64' 'aarch64')
license=('MIT')
depends=('wayland' 'json-c')
makedepends=('gcc' 'make')
source=()
sha256sums=()

# makepkg's default srcdir would collide with the checkout's src/ directory.
if [[ -n ${startdir:-} && ${BUILDDIR:-} -ef $startdir ]]; then
  BUILDDIR="$startdir/.makepkg"
fi

build() {
  cd "$startdir" || return 1
  make clean
  make \
    CXXFLAGS="$CXXFLAGS -Os -std=c++20 -Wall -Wextra -Wpedantic" \
    LDFLAGS="$LDFLAGS" STRIP_LDFLAGS=
}

check() {
  cd "$startdir" || return 1
  make check \
    CXXFLAGS="$CXXFLAGS -Os -std=c++20 -Wall -Wextra -Wpedantic"
}

package() {
  cd "$startdir" || return 1

  install -Dm755 build/wshift "$pkgdir/usr/bin/wshift"
  install -d "$pkgdir/usr/lib/systemd/user"
  sed 's|@BINDIR@|/usr/bin|g' packaging/wshift.service.in \
    > "$pkgdir/usr/lib/systemd/user/wshift.service"
  chmod 644 "$pkgdir/usr/lib/systemd/user/wshift.service"

  install -Dm644 README.md "$pkgdir/usr/share/doc/$pkgname/README.md"
  install -Dm644 LICENSE "$pkgdir/usr/share/licenses/$pkgname/LICENSE"
}
