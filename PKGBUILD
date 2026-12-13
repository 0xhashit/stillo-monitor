# Builds stillo-monitor from this checkout:  makepkg -f
# Each build gets a date-based version, so pacman -U always treats it as an upgrade.
pkgname=stillo-monitor
pkgver=0.1.0
pkgrel=1
pkgdesc='Stillo System Monitor: processes with search and end task, and live graphs of the processor, memory, graphics card, disks and network'
arch=('x86_64')
url='https://stillo.org'
license=('Apache-2.0')
depends=(gtk3 glib2 cairo pango)
makedepends=(meson ninja pkgconf gtk3)
optdepends=(
  'nvidia-utils: NVIDIA graphics card load, video memory, temperature and per-process use (NVML)'
  "polkit: ending another user's process (pkexec asks for permission)"
  'inter-font: the Stillo interface font'
  'stillo: opens from the Resource Monitor in the top bar'
)
options=(!debug)

_tree="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" 2>/dev/null && pwd)"
[[ -f "$_tree/meson.build" ]] || _tree="${startdir:-.}"

pkgver() {
  local base
  base=$(sed -n "s/^project('stillo-monitor', *'c', *version: *'\([^']*\)'.*/\1/p" "$_tree/meson.build")
  printf '%s.r%s' "${base:-0}" "$(date -u +%Y%m%d.%H%M%S)"
}

build() {
  meson setup "$srcdir/build" "$_tree" \
    --prefix /usr --libexecdir lib --sbindir bin \
    --buildtype plain --auto-features enabled --wrap-mode nodownload -D b_pie=true
  meson compile -C "$srcdir/build"
}

package() {
  meson install -C "$srcdir/build" --destdir "$pkgdir" --no-rebuild
  install -Dm644 "$_tree/NOTICE" "$pkgdir/usr/share/licenses/$pkgname/NOTICE"
}
