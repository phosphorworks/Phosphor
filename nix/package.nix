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
  bashInteractive,
  fish,
  zsh,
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
    name = "phosphor-libs-a58857c2ad0ffcc9475e7ab87409c53766544bc9.tar.gz";
    path = fetchurl {
      url = "https://github.com/phosphorworks/phosphor-libs/archive/a58857c2ad0ffcc9475e7ab87409c53766544bc9.tar.gz";
      # sha256 9c83472df9601f4fe20ac068e3d3a04e12133090f0943455ecc9564b929a6c51
      hash = "sha256-nINHLflgH0/iCsBo49OgThITMJDwlDRV7MlWS5KabFE=";
    };
  };
  depsArchives = linkFarm "phosphor-deps-archives" [
    phosphorLibsArchive
    {
      name = "phosphor-engine-libs-40efa074f4ac72e3cf820809bb7e194dfb6a7790.tar.gz";
      path = fetchurl {
        url = "https://github.com/phosphorworks/phosphor-engine-libs/archive/40efa074f4ac72e3cf820809bb7e194dfb6a7790.tar.gz";
        # sha256 c9c6745caaec1e52a9784d3d33893aeec6f8ec25b9fba47e287cad5baefc3c3c
        hash = "sha256-ycZ0XKrsHlKpeE09M4k67sb47CW5+6R+KHytW678PDw=";
      };
    }
    {
      name = "phosphor-components-84d097563a6de69f731213b4b75497e0718371fc.tar.gz";
      path = fetchurl {
        url = "https://github.com/phosphorworks/phosphor-components/archive/84d097563a6de69f731213b4b75497e0718371fc.tar.gz";
        # sha256 eb1eef72b4b86d51c93a1cd3cfb537074e4e4227f40ce4e4124d4e25d25b3a96
        hash = "sha256-6x7vcrS4bVHJOhzTz7U3B05OQif0DOTkEk1OJdJbOpY=";
      };
    }
    {
      name = "phosphor-shader-packs-d169d3ca3213acb2ccdfd3608eb3fb12663e199c.tar.gz";
      path = fetchurl {
        url = "https://github.com/phosphorworks/phosphor-shader-packs/archive/d169d3ca3213acb2ccdfd3608eb3fb12663e199c.tar.gz";
        # sha256 2f8b6b149d38b99062cb05a27c44689505258875072b4b22fe0e0852ab89df40
        hash = "sha256-L4trFJ04uZBiywWifERolQUliHUHK0si/g4IUquJ30A=";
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
    # The shells for the completion test. The bash of stdenv has no readline.
    bashInteractive
    fish
    zsh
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

  # placement.so, the split placement mode modules (placement-snapping.so,
  # placement-tiling.so, placement-scrolling.so), and the shared
  # phosphor-components and phosphor-settings translation catalogs ship from
  # Facet. Remove the subproject copies so Phosphor and Facet do not collide in
  # Nix profiles.
  postInstall = ''
    rm -f "$out/${qt6.qtbase.qtPluginPrefix}/phosphor-works/control/placement.so" \
          "$out/${qt6.qtbase.qtPluginPrefix}/phosphor-works/control/placement-snapping.so" \
          "$out/${qt6.qtbase.qtPluginPrefix}/phosphor-works/control/placement-tiling.so" \
          "$out/${qt6.qtbase.qtPluginPrefix}/phosphor-works/control/placement-scrolling.so" \
          "$out"/share/phosphor-works/translations/phosphor-components_*.qm \
          "$out"/share/phosphor-works/translations/phosphor-settings_*.qm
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
      # The fonts in the resources of Phosphor.Design.
      ofl
    ];
    platforms = [
      "x86_64-linux"
      "aarch64-linux"
    ];
  };
}
