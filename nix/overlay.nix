# weaselway's packages and patches to nixpkgs.
{
  freerdp,
  dxgdrm,
  wulkan,
}:

final: prev:
let
  inherit (prev) lib;

  # The mesa fork. nixpkgs' Mesa package only builds the Mesa major it was
  # written for, so each nixpkgs Mesa gets the fork branch that matches it.
  # To update one: set rev to the branch head and hash to "", build, and take
  # the hash from the error. version is the branch's VERSION file; reading it
  # from src would be import-from-derivation.
  mesaFork =
    if lib.versions.majorMinor prev.mesa.version == "26.3" then
      # branch mesa-26.3.3-wsl
      {
        version = "26.3.3";
        rev = "9b24873c936b6aa582b809339ff0df4fe372fe79";
        hash = "sha256-ItqhEqS+vy0rVx5Xd1UOFqdlfDvUZqLYtpYcd5TmJlw=";
      }
    else if lib.versionOlder prev.mesa.version "27" then
      throw "weaselway needs a nixpkgs with Mesa 26.3 or newer (NixOS 26.11), this one has ${prev.mesa.version}"
    else
      # branch main
      {
        version = "27.0.0-devel";
        rev = "b661212774e794cc6e94cc93e321354f677b30d0";
        hash = "sha256-TumAo0X98M07Ivbjvi9oZzUC910NjxD9lM1WIzv1pfY=";
      };

  mesaDrivers = {
    # d3d12 does the work, llvmpipe is the fallback without a GPU.
    galliumDrivers = [
      "d3d12"
      "llvmpipe"
      "softpipe"
      "zink"
    ];
    vulkanDrivers = [
      "microsoft-experimental"
      "swrast"
    ];
  };

  # patches/index.json, written by patches/weaselway-patches.py, lists each
  # series and patch with the versions it applies to (since <= v < until).
  patchIndex = builtins.fromJSON (builtins.readFile ../patches/index.json);
  covers =
    version: entry:
    (entry.since == null || lib.versionAtLeast version entry.since)
    && (entry.until == null || lib.versionOlder version entry.until);
  seriesPatches =
    project: version:
    let
      series = lib.filter (covers version) patchIndex.${project}.series;
    in
    if series == [ ] then
      throw "weaselway has no ${project} patches for ${version}; port them with patches/weaselway-patches.py"
    else
      map (
        patch:
        # builtins.path, or every change to this repo would rebuild the package.
        builtins.path {
          name = baseNameOf patch.file;
          path = ../patches + "/${patch.file}";
        }
      ) (lib.filter (covers version) (lib.head series).patches);
in
{
  # Not a replacement for pkgs.mesa, which would rebuild everything linking
  # libgbm. The module uses it as hardware.graphics.package.
  weaselway-mesa = (prev.mesa.override mesaDrivers).overrideAttrs (old: {
    version = "${mesaFork.version}-weaselway";
    src = final.fetchFromGitHub {
      owner = "weaselway";
      repo = "mesa";
      inherit (mesaFork) rev hash;
    };

    # Drops nixpkgs' check that the GL headers match its own mesa release.
    postPatch = ''
      patchShebangs .
    '';

    mesonFlags = old.mesonFlags ++ [
      # Rusticl's crates are pinned to nixpkgs' mesa release; the rest is for
      # drivers we do not build.
      (lib.mesonBool "gallium-rusticl" false)
      (lib.mesonBool "teflon" false)
      (lib.mesonEnable "intel-rt" false)
      (lib.mesonOption "tools" "")
      # The Intel driver's shader compiler brings its own libLLVM-14. glibc
      # binds GNU unique symbols process-wide, ignoring versions, so a shared
      # libLLVM loaded first hands it foreign FoldingSet tables and it crashes
      # (Firefox on startup). Linked statically, LLVM's symbols stay local.
      (lib.mesonEnable "shared-llvm" false)
    ];
    # Static LLVM links its system libraries itself.
    buildInputs = old.buildInputs ++ [ final.libxml2 ];

    # Without rusticl there is no libRusticlOpenCL.so to add an rpath to.
    postFixup = builtins.replaceStrings [ " $opencl/lib/libRusticlOpenCL.so" ] [ "" ] old.postFixup;
  });

  # The Mesa for weaselway.wulkan: nixpkgs' own with our fixes to Zink and
  # Venus. The fork above is about d3d12, which wulkan does without.
  weaselway-mesa-wulkan = prev.mesa.overrideAttrs (old: {
    patches = (old.patches or [ ]) ++ seriesPatches "mesa" old.version;
  });

  # FreeRDP's FFmpeg backend treats 16-bit PCM as unsigned, which garbles
  # audio both ways. Only weaselwayd links this one. Fixed upstream in 3.34.2
  # (FreeRDP/FreeRDP#14492).
  weaselway-freerdp =
    if lib.versionOlder prev.freerdp.version "3.34.2" then
      prev.freerdp.overrideAttrs (old: {
        patches = (old.patches or [ ]) ++ [ ./freerdp-dsp-ffmpeg-pcm-s16.patch ];
      })
    else
      prev.freerdp;

  # The compositors get the patch series in ../patches that covers their
  # version (patches/README.md): mutter follows the viewer's resizes, KWin
  # reports its damage, aquamarine and Hyprland follow mode changes, and
  # KWin and Hyprland send no frame when only the cursor moved.
  mutter = prev.mutter.overrideAttrs (old: {
    patches = (old.patches or [ ]) ++ seriesPatches "mutter" old.version;
  });
  kdePackages = prev.kdePackages.overrideScope (
    kfinal: kprev: {
      kwin = kprev.kwin.overrideAttrs (old: {
        patches = (old.patches or [ ]) ++ seriesPatches "kwin" old.version;
      });
    }
  );
  aquamarine = prev.aquamarine.overrideAttrs (old: {
    patches = (old.patches or [ ]) ++ seriesPatches "aquamarine" old.version;
  });
  hyprland = prev.hyprland.overrideAttrs (old: {
    patches = (old.patches or [ ]) ++ seriesPatches "hyprland" old.version;
  });

  # The userspace half of dxgdrm's virtual display.
  weaselwayd = final.stdenv.mkDerivation {
    pname = "weaselwayd";
    version = "0";
    src = ../weaselwayd;

    nativeBuildInputs = [
      final.pkg-config
      final.wayland-scanner
    ];
    buildInputs = [
      final.libglvnd
      final.libgbm
      final.libdrm
      final.weaselway-freerdp
      final.glib
      final.libpng
      final.wayland
      final.wayland-protocols
    ];

    doCheck = true;
    checkTarget = "check";
    # di-edid-decode, for the EDIDs.
    nativeCheckInputs = [ final.libdisplay-info ];

    # dxgdrm_drm.h lives with the module.
    makeFlags = [
      "DXGDRM_INCLUDE=${dxgdrm}"
      "PREFIX=${placeholder "out"}"
    ];
  };

  # dxgdrm.ko for every WSL kernel the dxgdrm flake knows, plus its udev rules.
  weaselway-dxgdrm =
    dxgdrm.packages.${final.stdenv.buildPlatform.system}.${
      if final.stdenv.hostPlatform.isAarch64 then "dxgdrm-all-arm64" else "dxgdrm-all"
    };

  # wulkan.ko for every WSL kernel, wulkand and wulkan-host.exe.
  weaselway-wulkan = wulkan.packages.${final.stdenv.buildPlatform.system}.wulkan;

  # sdl-freerdp.exe and its DLLs, cross-compiled by the freerdp flake for the
  # Windows that runs this distro: the same architecture.
  weaselway-viewer =
    freerdp.packages.${final.stdenv.buildPlatform.system}.${
      if final.stdenv.hostPlatform.isAarch64 then "sdl-freerdp-arm64" else "sdl-freerdp"
    };

  # Copies a program to a Windows directory, for weaselway.copyTo.
  weaselway-copy-to-windows = final.writeShellApplication {
    name = "weaselway-copy-to-windows";
    runtimeInputs = [ final.coreutils ];
    text = builtins.readFile ../libexec/copy-to-windows.sh;
  };

  weaselway-scripts =
    let
      script =
        name: runtimeInputs:
        final.writeShellApplication {
          inherit name runtimeInputs;
          text = builtins.readFile (../bin + "/${name}.sh");
          # Linted by this repo's flake check.
          checkPhase = "";
          bashOptions = [ ];
        };
    in
    final.symlinkJoin {
      name = "weaselway-scripts";
      paths = [
        (script "ww-start-session" [
          final.coreutils
          final.gnugrep
          final.kbd
          final.systemd
        ])
        (final.writeShellApplication {
          name = "ww-start-viewer";
          runtimeInputs = [
            final.gnused
            final.systemd
            final.util-linux
            final.weaselway-copy-to-windows
          ];
          # The viewer runs from the store over \\wsl.localhost, so it updates
          # with the flake.
          text = ''
            : "''${WEASELWAY_VIEWER:=${final.weaselway-viewer}/bin/sdl-freerdp.exe}"
            export WEASELWAY_VIEWER
          ''
          + builtins.readFile ../bin/ww-start-viewer.sh;
          checkPhase = "";
          bashOptions = [ ];
        })
        (script "ww-install-viewer-link" [
          final.bash
          final.coreutils
        ])
        (script "ww-disable-touchpad-gestures" [
          final.coreutils
        ])
      ];
    };
}
