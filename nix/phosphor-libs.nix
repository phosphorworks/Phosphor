# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The Phosphor libraries that Phosphor links, built on their own from the
# phosphor-libs commit that cmake/PhosphorCompositorDependencies.cmake pins:
# the libraries, their headers and CMake packages, and the Qt plugins and QML
# modules in Qt's directories. package.nix gives the archive of that commit as
# src, and the archives that the commit pins (Luau, jsoncons) as archives.
#
# Built as a separate derivation so changes to Phosphor do not rebuild
# phosphor-libs, and the Nix job of the shared CI caches it via
# passthru.dependencies. Phosphor links it with -DPHOSPHOR_LIBS_INSTALLED=ON.
{
  stdenv,
  cmake,
  ninja,
  pkg-config,
  kdePackages,
  wayland-scanner,
  qt6,
  wayland,
  vulkan-headers,
  pipewire,
  src,
  version,
  archives,
}:

stdenv.mkDerivation {
  pname = "phosphor-libs";
  inherit src version;

  nativeBuildInputs = [
    cmake
    ninja
    pkg-config
    kdePackages.extra-cmake-modules
    wayland-scanner
  ];

  buildInputs = [
    qt6.qtbase
    qt6.qtdeclarative
    qt6.qtshadertools
    qt6.qtsvg
    qt6.qtwayland
    wayland
    vulkan-headers
    # phosphor-audio captures desktop audio through PipeWire.
    pipewire
  ];

  dontWrapQtApps = true;

  cmakeFlags = [
    "-DCMAKE_BUILD_TYPE=Release"
    "-DBUILD_TESTING=OFF"
    "-DPHOSPHOR_LIBS_PACKAGES=OFF"
    "-DPHOSPHORSHORTCUTS_USE_KGLOBALACCEL=OFF"
    "-DPHOSPHOR_DEPS_ARCHIVES=${archives}"
    "-DKDE_INSTALL_QTPLUGINDIR=${placeholder "out"}/${qt6.qtbase.qtPluginPrefix}"
    "-DKDE_INSTALL_QMLDIR=${placeholder "out"}/${qt6.qtbase.qtQmlPrefix}"
  ];
}
