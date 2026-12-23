# SPDX-FileCopyrightText: 2026 Phosphor Works Team
# SPDX-License-Identifier: GPL-3.0-or-later
#
# The Phosphor Wayland compositor package: phosphor, phosphorctl, the bundled
# shader packs, curves, and XCursor themes, placement host metadata, and
# Wayland session files.
# It links the phosphor-libs commit pinned in
# cmake/PhosphorCompositorDependencies.cmake, built as its own derivation in
# nix/phosphor-libs.nix (passthru.phosphorLibs).
#
# passthru.dependencies holds every derivation built from pinned sources that
# is not Phosphor itself (phosphor-libs and the pinned archives). The Nix job
# of the shared CI caches it so changes to Phosphor alone do not rebuild
# phosphor-libs.
{
  lib,
  stdenv,
  callPackage,
  fetchurl,
  linkFarm,
  cmake,
  ninja,
  pkg-config,
  qt6,
  kdePackages,
  wayland,
  wayland-protocols,
  wayland-scanner,
  libdrm,
  systemd,
  libinput,
  seatd,
  libxkbcommon,
  libxcb,
  libxcb-wm,
  vulkan-headers,
  vulkan-loader,
  dbus,
  ffmpeg-headless,
  util-linux,
  mesa,
  wayland-utils,
  xwayland,
  xkeyboard_config,
  makeFontsConf,
  dejavu_fonts,
  src,
  version,
  withTests ? true,
}:

let
  # Archives pinned in cmake/PhosphorCompositorDependencies.cmake. The Nix
  # sandbox has no network, so each archive is fetched as a fixed-output
  # derivation and passed to CMake via PHOSPHOR_DEPS_ARCHIVES under its exact
  # FILE name. fetchurl hashes the archive file directly to match the CMake pin.
  phosphorLibsArchive = {
    name = "phosphor-libs-b5c0a8be9d258f71efe60a762fa1ec0d3a7f48bb.tar.gz";
    path = fetchurl {
      url = "https://github.com/phosphorworks/phosphor-libs/archive/b5c0a8be9d258f71efe60a762fa1ec0d3a7f48bb.tar.gz";
      # sha256 5e85863744ca484cf78d57d72f7ccb75ef8ab43e93ae0ad6c90303fa1256720c
      hash = "sha256-XoWGN0TKSEz3jVfXL3zLde+KtD6TrgrWyQMD+hJWcgw=";
    };
  };
  depsArchives = linkFarm "phosphor-deps-archives" [
    phosphorLibsArchive
    {
      name = "phosphor-engine-libs-6de693b0c8ed3ccf736a1c48e48f0052f31af28c.tar.gz";
      path = fetchurl {
        url = "https://github.com/phosphorworks/phosphor-engine-libs/archive/6de693b0c8ed3ccf736a1c48e48f0052f31af28c.tar.gz";
        # sha256 97f8986f4e62b0246bc43efd833efbb3fe0b2bfe31e8492670cfbb867c5855f3
        hash = "sha256-l/iYb05isCRrxD79gz77s/4LK/4x6EkmcM+7hnxYVfM=";
      };
    }
    {
      name = "phosphor-components-a9d47c0393289a66a9877e23810e0710413c1719.tar.gz";
      path = fetchurl {
        url = "https://github.com/phosphorworks/phosphor-components/archive/a9d47c0393289a66a9877e23810e0710413c1719.tar.gz";
        # sha256 6f7b1bd6991f1e6b22b5df59c4828002e293b82a30917afd0a04a7eb961ae231
        hash = "sha256-b3sb1pkfHmsitd9ZxIKAAuKTuCowkXr9CgSn65Ya4jE=";
      };
    }
    {
      name = "phosphor-shader-packs-d13a2ddd95c04846683e8a897f702b1d579eb125.tar.gz";
      path = fetchurl {
        url = "https://github.com/phosphorworks/phosphor-shader-packs/archive/d13a2ddd95c04846683e8a897f702b1d579eb125.tar.gz";
        # sha256 3d9ca4defce1d55b1bf50294615d0c4d8805f60deb7d6e2d922032d71cd67034
        hash = "sha256-PZyk3vzh1Vsb9QKUYV0MTYgF9g3rfW4tkiAy1xzWcDQ=";
      };
    }
    {
      name = "phosphor-branding-0.4.0.tar.gz";
      path = fetchurl {
        url = "https://github.com/phosphorworks/branding/releases/download/v0.4.0/phosphor-branding-0.4.0.tar.gz";
        # sha256 f0b7996f71a3916fb7ca6ccfe20f015011abc7369b1495a4cbe0da36114bd5e4
        hash = "sha256-8LeZb3GjkW+3ymzP4g8BUBGrxzabFJWky+DaNhFL1eQ=";
      };
    }
  ];

  # Standalone phosphor-libs derivation built from the pinned commit with the
  # Luau and jsoncons archives pinned by that commit.
  phosphorLibs = callPackage ./phosphor-libs.nix {
    src = phosphorLibsArchive.path;
    version = lib.removeSuffix ".tar.gz" (lib.removePrefix "phosphor-libs-" phosphorLibsArchive.name);
    archives = linkFarm "phosphor-libs-deps-archives" [
      {
        name = "luau-0.745.tar.gz";
        path = fetchurl {
          url = "https://github.com/luau-lang/luau/archive/refs/tags/0.745.tar.gz";
          # sha256 53c22773bace6cabbabaead576fbc08d11a0317fce11a3dbf9d027dda6849248
          hash = "sha256-U8Inc7rObKu6uurVdvvAjRGgMX/OEaPb+dAn3aaEkkg=";
        };
      }
      {
        name = "jsoncons-1.10.0.tar.gz";
        path = fetchurl {
          url = "https://github.com/danielaparker/jsoncons/archive/refs/tags/v1.10.0.tar.gz";
          # sha256 c829350a2eece662beb378143e2ab1c1cbb07d703687bf168626665a8a7d8bc1
          hash = "sha256-yCk1Ci7s5mK+s3gUPiqxwcuwfXA2h78WhiZmWop9i8E=";
        };
      }
    ];
  };
in
stdenv.mkDerivation {
  pname = "phosphor";
  inherit version src;

  nativeBuildInputs = [
    cmake
    ninja
    pkg-config
    kdePackages.extra-cmake-modules
    wayland-scanner
    qt6.wrapQtAppsHook
  ];

  buildInputs = [
    phosphorLibs
    qt6.qtbase
    qt6.qtdeclarative
    qt6.qtshadertools
    qt6.qtsvg
    qt6.qtwayland
    kdePackages.kirigami
    wayland
    wayland-protocols
    libdrm
    systemd
    libinput
    seatd
    libxkbcommon
    libxcb
    libxcb-wm
    vulkan-headers
    vulkan-loader
  ];

  nativeCheckInputs = [
    dbus
    # scripts/nested/record.sh encodes H.264 with it in test_phase3_nested.
    ffmpeg-headless
    # scripts/nested/record.sh starts ffmpeg with setsid and setpriv.
    util-linux
    mesa
    wayland-utils
    xwayland
    xkeyboard_config
  ];

  cmakeFlags = [
    "-DCMAKE_BUILD_TYPE=Release"
    "-DBUILD_TESTING=${if withTests then "ON" else "OFF"}"
    "-DPHOSPHOR_DEPS_ARCHIVES=${depsArchives}"
    "-DPHOSPHOR_LIBS_INSTALLED=ON"
    "-DKDE_INSTALL_QTPLUGINDIR=${placeholder "out"}/${qt6.qtbase.qtPluginPrefix}"
    "-DKDE_INSTALL_QMLDIR=${placeholder "out"}/${qt6.qtbase.qtQmlPrefix}"
  ];

  postPatch = ''
    patchShebangs scripts/nested
  '';

  doCheck = withTests;

  preCheck = ''
    for ((i = 0; i + 3 < ''${#qtWrapperArgs[@]}; i++)); do
      if [[ "''${qtWrapperArgs[i]}" == --prefix ]]; then
        case "''${qtWrapperArgs[i + 1]}" in
          NIXPKGS_QT6_QML_IMPORT_PATH | QT_PLUGIN_PATH)
            addToSearchPath "''${qtWrapperArgs[i + 1]}" "''${qtWrapperArgs[i + 3]}"
            ;;
        esac
      fi
    done
    export NIXPKGS_QT6_QML_IMPORT_PATH QT_PLUGIN_PATH
    export FONTCONFIG_FILE=${makeFontsConf { fontDirectories = [ dejavu_fonts ]; }}
    export XKB_CONFIG_ROOT="${xkeyboard_config}/share/X11/xkb"
    for icd in ${mesa}/share/vulkan/icd.d/lvp_icd.*.json; do
      if [[ -f "$icd" ]]; then
        export VK_DRIVER_FILES="$icd"
        export VK_ICD_FILENAMES="$icd"
        break
      fi
    done
    test -n "''${VK_DRIVER_FILES:-}" || {
      echo "error: no lavapipe ICD found in ${mesa}/share/vulkan/icd.d" >&2
      exit 1
    }
    export HOME="$(mktemp -d)"
    export XDG_RUNTIME_DIR="$(mktemp -d)"
    chmod 0700 "$XDG_RUNTIME_DIR"
    export CTEST_OUTPUT_ON_FAILURE=1
  '';

  checkPhase = ''
    runHook preCheck
    ctest --output-on-failure --no-tests=error -j 3
    runHook postCheck
  '';

  passthru = {
    inherit phosphorLibs;
    dependencies = linkFarm "phosphor-dependencies" [
      {
        name = "phosphor-libs";
        path = phosphorLibs;
      }
      {
        name = "archives";
        path = depsArchives;
      }
    ];
  };

  meta = {
    description = "Wayland compositor with a Qt-free core, Vulkan QRhi renderer, and in-process placement engines";
    homepage = "https://github.com/phosphorworks/Phosphor";
    mainProgram = "phosphor";
    license = with lib.licenses; [
      gpl3Plus
      lgpl21Plus
      mit
      boost
      bsd3
      hpndSellVariant
      cc-by-sa-40
      cc0
    ];
    platforms = [
      "x86_64-linux"
      "aarch64-linux"
    ];
  };
}
