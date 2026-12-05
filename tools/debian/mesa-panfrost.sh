#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Build a Mali-G615 capable Mesa (panfrost GL + panvk Vulkan, llvmpipe as the CPU fallback; trixie's LLVM 19) for Debian 13 "trixie"
# arm64 and package it as mesa-tb375fc_<ver>_arm64.deb.
# Source: Debian's own Mesa source package from experimental (checked by apt).
# The package installs to /opt/mesa-tb375fc and puts that first in the linker
# path, so it does not overwrite Debian's Mesa files. Removing the package
# brings Debian's Mesa back.
# Run as root inside a debian:trixie arm64 container.  Usage: mesa-panfrost.sh OUTDIR
set -euo pipefail
out=$(realpath -m "${1:?output directory}")
mkdir -p "$out"
export DEBIAN_FRONTEND=noninteractive
prefix=/opt/mesa-tb375fc
cat > /etc/apt/sources.list.d/build.sources <<'SRC'
Types: deb-src
URIs: http://deb.debian.org/debian
Suites: experimental
Components: main
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg

Types: deb
URIs: http://deb.debian.org/debian
Suites: trixie-backports
Components: main
Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg
SRC
apt-get update -q
# Mesa 26.3 bundles wayland-protocols 1.49, whose XML needs a newer wayland-scanner than trixie's 1.23.
# Use only the scanner from trixie-backports (a build tool), so the libraries still link against trixie's
# libwayland and the package installs on plain Debian 13.
apt-get install -y -q --no-install-recommends libwayland-bin libexpat1 libxml2 libffi8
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
apt-get source -q --download-only mesa/experimental
dpkg-source -x mesa_*.dsc src >/dev/null
ver=$(dpkg-parsechangelog -l src/debian/changelog -S Version)
upver=${ver%-*}
echo "Mesa $ver (upstream $upver)" | tee "$out/build.log"
cd src
meson setup build --prefix="$prefix" --libdir=lib --buildtype=release -Db_ndebug=true \
  -Dgallium-drivers=panfrost,llvmpipe -Dvulkan-drivers=panfrost -Dllvm=enabled -Dshared-llvm=enabled \
  -Dplatforms=x11,wayland -Degl=enabled -Dgbm=enabled -Dglx=dri -Dglvnd=enabled \
  -Dgles1=disabled -Dgles2=enabled -Dlmsensors=enabled \
  -Dgallium-va=disabled -Dgallium-rusticl=false -Dvalgrind=disabled -Dlibunwind=disabled \
  -Dvideo-codecs= -Dtools= >>"$out/build.log" 2>&1 || { tail -n 60 "$out/build.log"; exit 1; }
ninja -C build >>"$out/build.log" 2>&1 || { tail -n 80 "$out/build.log"; exit 1; }
pkg="$work/pkg"
DESTDIR="$pkg" meson install -C build --no-rebuild >>"$out/build.log" 2>&1
# Point libglvnd and the dynamic linker at the new tree.
mkdir -p "$pkg/usr/share/glvnd/egl_vendor.d" "$pkg/etc/ld.so.conf.d"
cat > "$pkg/usr/share/glvnd/egl_vendor.d/10_mesa_tb375fc.json" <<JSON
{
    "file_format_version" : "1.0.0",
    "ICD" : { "library_path" : "$prefix/lib/libEGL_mesa.so.0" }
}
JSON
rm -f "$pkg$prefix/share/glvnd/egl_vendor.d/50_mesa.json"
# The Vulkan loader reads ICDs from /usr/share/vulkan/icd.d; Mesa's JSON already names the absolute library path.
mkdir -p "$pkg/usr/share/vulkan/icd.d"
for icd in "$pkg$prefix"/share/vulkan/icd.d/*.json; do
  [ -e "$icd" ] || { echo "stop: no Vulkan ICD was installed" >&2; exit 1; }
  grep -q "\"$prefix/lib/" "$icd" || { echo "stop: $icd does not name $prefix/lib" >&2; exit 1; }
  mv "$icd" "$pkg/usr/share/vulkan/icd.d/$(basename "${icd%.json}")-tb375fc.json"
done
# 00- sorts before Debian's aarch64-linux-gnu.conf, so these libraries win.
echo "$prefix/lib" > "$pkg/etc/ld.so.conf.d/00-mesa-tb375fc.conf"
# Package metadata; dependencies come from the libraries actually linked.
mkdir -p "$pkg/DEBIAN" "$work/shl/debian"
cd "$work/shl"
printf 'Source: mesa-tb375fc\n\nPackage: mesa-tb375fc\nArchitecture: arm64\n' > debian/control
mapfile -d '' libs < <(find "$pkg$prefix" -type f -name '*.so*' -print0)
deps=$(dpkg-shlibdeps -O -l"$pkg$prefix/lib" "${libs[@]}" 2>>"$out/build.log" | sed -n 's/^shlibs:Depends=//p')
cat > "$pkg/DEBIAN/control" <<CTL
Package: mesa-tb375fc
Version: ${upver}~tb375fc1
Architecture: arm64
Maintainer: TB375FC builder <builder@localhost>
Depends: ${deps:+$deps, }libglvnd0, libegl1, libgl1, libgles2, libvulkan1
Section: libs
Priority: optional
Description: Mesa $upver panfrost and panvk (Mali-G615) for Debian 13 on the Lenovo TB375FC
 Built from Debian's mesa $ver source with the panfrost and llvmpipe Gallium
 drivers and the panvk Vulkan driver, using trixie's LLVM 19. Installed in $prefix and placed first in the
 dynamic linker path; remove the package to return to Debian's Mesa.
CTL
printf '#!/bin/sh\nset -e\nldconfig\n' > "$pkg/DEBIAN/postinst"
printf '#!/bin/sh\nset -e\nldconfig\n' > "$pkg/DEBIAN/postrm"
chmod 755 "$pkg/DEBIAN/postinst" "$pkg/DEBIAN/postrm"
deb="$out/mesa-tb375fc_${upver}~tb375fc1_arm64.deb"
! grep -q "libwayland-client0 (>= 1.2[4-9]" "$pkg/DEBIAN/control" || { echo "stop: links against a libwayland newer than trixie" >&2; exit 1; }
dpkg-deb --root-owner-group -Zxz -b "$pkg" "$deb"
dpkg-deb -I "$deb" | tee -a "$out/build.log"
dpkg-deb -c "$deb" | awk '{print $6}' | grep -E '\.so|\.json|\.conf' | tee -a "$out/build.log"
( cd "$out" && sha256sum ./*.deb > SHA256SUMS && cat SHA256SUMS )
