#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build Mesa panfrost+panvk (Mali-G615) for Debian 13 trixie arm64 directly from archive.mesa3d.org
# with raykennedy777 patch 0144 (Google Maps stencil-invalidate flicker fix).
# Prefers Mesa 26.3.1 (to upgrade cleanly past 26.3.1~tb375fc1), falls back to 26.3.0-rc3 (verified sha256).
set -euo pipefail
out=$(realpath -m "${1:?output directory}")
patchfile=$(realpath -m "${2:?panfrost patch path}")
mkdir -p "$out"
export DEBIAN_FRONTEND=noninteractive
prefix=/opt/mesa-tb375fc

cat > /etc/apt/sources.list.d/build.sources <<'SRC'
Types: deb
URIs: http://deb.debian.org/debian
Suites: trixie-backports
Components: main
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg
SRC

apt-get update -q
apt-get install -y -q --no-install-recommends libwayland-bin libexpat1 libxml2 libffi8 patch curl xz-utils
( cd "$(mktemp -d)" && apt-get download -q -t trixie-backports libwayland-bin && dpkg-deb -x libwayland-bin_*.deb x \
  && install -m755 x/usr/bin/wayland-scanner /usr/local/bin/wayland-scanner \
  && dpkg-divert --local --rename --add /usr/bin/wayland-scanner >/dev/null \
  && ln -sf /usr/local/bin/wayland-scanner /usr/bin/wayland-scanner && wayland-scanner --version )

apt-get install -y -q --no-install-recommends build-essential dpkg-dev ca-certificates pkgconf \
  meson ninja-build bison flex python3-mako python3-yaml python3-pycparser python3-packaging \
  libdrm-dev libexpat1-dev zlib1g-dev libzstd-dev libglvnd-dev libglvnd-core-dev \
  libwayland-dev libwayland-egl-backend-dev wayland-protocols libx11-dev libx11-xcb-dev libxext-dev \
  libxfixes-dev libxcb-glx0-dev libxcb-dri2-0-dev libxcb-dri3-dev libxcb-present-dev libxcb-randr0-dev \
  libxcb-shm0-dev libxcb-sync-dev libxcb-xfixes0-dev libxshmfence-dev libxxf86vm-dev libxrandr-dev \
  libsensors-dev libelf-dev libdisplay-info-dev \
  llvm-19-dev libclang-19-dev libclang-cpp19-dev libclc-19-dev libclc-19 libllvmspirvlib-19-dev llvm-spirv-19 \
  spirv-tools libpolly-19-dev glslang-tools

work=$(mktemp -d)
cd "$work"

upver=""
pkgver=""
if curl -fsSL -o mesa-26.3.1.tar.xz "https://archive.mesa3d.org/mesa-26.3.1.tar.xz"; then
  tar -xf mesa-26.3.1.tar.xz
  mv mesa-26.3.1 src
  upver="26.3.1"
  pkgver="26.3.1~tb375fc2"
else
  echo "Mesa 26.3.1 tarball unavailable; downloading verified mesa-26.3.0-rc3.tar.xz"
  curl -fsSL -o mesa-26.3.0-rc3.tar.xz "https://archive.mesa3d.org/mesa-26.3.0-rc3.tar.xz"
  echo "3600c01f11439628d0a85de5ed9cb76f297d13e9783cdeecb91aa685055c9942  mesa-26.3.0-rc3.tar.xz" | sha256sum -c -
  tar -xf mesa-26.3.0-rc3.tar.xz
  mv mesa-26.3.0-rc3 src
  upver="26.3.0-rc3"
  pkgver="26.3.0~rc3~tb375fc2"
fi

echo "Mesa upstream $upver -> package $pkgver" | tee "$out/build.log"
cd src
if patch -p1 --dry-run < "$patchfile" >>"$out/build.log" 2>&1; then
  patch -p1 < "$patchfile" | tee -a "$out/build.log"
  echo "Applied panfrost-invalidate-keeps-stencil.patch cleanly" | tee -a "$out/build.log"
elif grep -q "panfrost_any_batch_reads_rsrc(ctx, rsrc)" src/gallium/drivers/panfrost/pan_resource.c; then
  echo "Patch already present upstream in Mesa $upver" | tee -a "$out/build.log"
else
  echo "ERROR: patch 0144 did not apply cleanly on Mesa $upver" | tee -a "$out/build.log" >&2
  exit 1
fi

meson setup build --prefix="$prefix" --libdir=lib --buildtype=release -Db_ndebug=true \
  -Dgallium-drivers=panfrost,llvmpipe -Dvulkan-drivers=panfrost -Dllvm=enabled -Dshared-llvm=enabled \
  -Dplatforms=x11,wayland -Degl=enabled -Dgbm=enabled -Dglx=dri -Dglvnd=enabled \
  -Dgles1=disabled -Dgles2=enabled -Dlmsensors=enabled \
  -Dgallium-va=disabled -Dgallium-rusticl=false -Dvalgrind=disabled -Dlibunwind=disabled \
  -Dvideo-codecs= -Dtools= >>"$out/build.log" 2>&1 || { tail -n 60 "$out/build.log"; exit 1; }
ninja -C build >>"$out/build.log" 2>&1 || { tail -n 80 "$out/build.log"; exit 1; }

pkg="$work/pkg"
DESTDIR="$pkg" meson install -C build --no-rebuild >>"$out/build.log" 2>&1
mkdir -p "$pkg/usr/share/glvnd/egl_vendor.d" "$pkg/etc/ld.so.conf.d"
cat > "$pkg/usr/share/glvnd/egl_vendor.d/10_mesa_tb375fc.json" <<JSON
{
    "file_format_version" : "1.0.0",
    "ICD" : { "library_path" : "$prefix/lib/libEGL_mesa.so.0" }
}
JSON
rm -f "$pkg$prefix/share/glvnd/egl_vendor.d/50_mesa.json"
mkdir -p "$pkg/usr/share/vulkan/icd.d"
for icd in "$pkg$prefix"/share/vulkan/icd.d/*.json; do
  [ -e "$icd" ] || { echo "stop: no Vulkan ICD was installed" >&2; exit 1; }
  grep -q "\"$prefix/lib/" "$icd" || { echo "stop: $icd does not name $prefix/lib" >&2; exit 1; }
  mv "$icd" "$pkg/usr/share/vulkan/icd.d/$(basename "${icd%.json}")-tb375fc.json"
done
echo "$prefix/lib" > "$pkg/etc/ld.so.conf.d/00-mesa-tb375fc.conf"
mkdir -p "$pkg/DEBIAN" "$work/shl/debian"
cd "$work/shl"
printf 'Source: mesa-tb375fc\n\nPackage: mesa-tb375fc\nArchitecture: arm64\n' > debian/control
mapfile -d '' libs < <(find "$pkg$prefix" -type f -name '*.so*' -print0)
deps=$(dpkg-shlibdeps -O -l"$pkg$prefix/lib" "${libs[@]}" 2>>"$out/build.log" | sed -n 's/^shlibs:Depends=//p')
cat > "$pkg/DEBIAN/control" <<CTL
Package: mesa-tb375fc
Version: ${pkgver}
Architecture: arm64
Maintainer: TB375FC builder <builder@localhost>
Depends: ${deps:+$deps, }libglvnd0, libegl1, libgl1, libgles2, libvulkan1
Section: libs
Priority: optional
Description: Mesa $upver panfrost and panvk (Mali-G615) + Google Maps stencil fix for TB375FC Debian 13
 Built from archive.mesa3d.org mesa-$upver with panfrost-invalidate-keeps-stencil.patch (raykennedy777 0144).
 Installed in $prefix; remove package to revert to Debian Mesa.
CTL
printf '#!/bin/sh\nset -e\nldconfig\n' > "$pkg/DEBIAN/postinst"
printf '#!/bin/sh\nset -e\nldconfig\n' > "$pkg/DEBIAN/postrm"
chmod 755 "$pkg/DEBIAN/postinst" "$pkg/DEBIAN/postrm"
deb="$out/mesa-tb375fc_${pkgver}_arm64.deb"
! grep -q "libwayland-client0 (>= 1.2[4-9]" "$pkg/DEBIAN/control" || { echo "stop: links against libwayland newer than trixie" >&2; exit 1; }
dpkg-deb --root-owner-group -Zxz -b "$pkg" "$deb"
dpkg-deb -I "$deb" | tee -a "$out/build.log"
( cd "$out" && sha256sum ./*.deb > SHA256SUMS.mesa && cat SHA256SUMS.mesa )
