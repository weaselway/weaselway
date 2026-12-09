# weaselway's packages and patches to nixpkgs.
{
  freerdp,
  dxgdrm,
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
      # branch mesa-26.3.1-wsl
      {
        version = "26.3.1";
        rev = "cece573ac17f705736205decb30e471c4e4601dd";
        hash = "sha256-KvwM2aq7eeS22g6t9rPOXVGxTTA2jSKa1FP3bJy2jf0=";
      }
    else if lib.versionOlder prev.mesa.version "27" then
      # branch mesa-26.2.8-wsl
      {
        version = "26.2.8";
        rev = "f51d677c478468854ce79a60e0cf62d96c0f71d7";
        hash = "sha256-tsoETYj4DPMkXVI18W7jTtWDyGvTezgd7mZzQ6/47vo=";
      }
    else
      # branch main
      {
        version = "27.0.0-devel";
        rev = "dbdc128bc533673abde6c1f78ebd7c4a0c2fb503";
        hash = "sha256-IyPdT8GtGuR9Gpo8Akd1habNXh5W4q88QhoE4mT2URw=";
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

  # The overview keeps its old size when the stage is resized, which the
  # viewer does all the time. From main of github.com/weaselway/mutter.
  mutter = prev.mutter.overrideAttrs (old: {
    # builtins.path, or every change to this repo would rebuild mutter.
    patches = (old.patches or [ ]) ++ [
      (builtins.path {
        name = "mutter-stage-relayout.patch";
        path = ./mutter-stage-relayout.patch;
      })
      # A failed device open closed fd 0, which can be the KMS fd: GNOME hung
      # when WSL's vgem came back through udev. Also from that main.
      (builtins.path {
        name = "mutter-kms-fd0.patch";
        path = ./mutter-kms-fd0.patch;
      })
      # With 2+ monitors every view but the last had a viewport past its
      # framebuffer; Intel Gen9's D3D12 driver squeezes such stencil-clipped
      # draws, leaving trails while dragging windows.
      (builtins.path {
        name = "mutter-viewport-in-fb.patch";
        path = ./mutter-viewport-in-fb.patch;
      })
    ];
  });

  # KWin reports its damage (FB_DAMAGE_CLIPS), so weaselwayd does not read
  # back the whole screen. Backports of master of github.com/weaselway/kde-kwin,
  # picked by KWin's version.
  kdePackages = prev.kdePackages.overrideScope (
    kfinal: kprev: {
      kwin = kprev.kwin.overrideAttrs (
        old:
        let
          series =
            if lib.versionOlder old.version "6.7" then
              "6.6"
            else if lib.versionOlder old.version "6.8" then
              "6.7"
            else
              "6.8";
          patch =
            name:
            builtins.path {
              name = "kwin-${name}.patch";
              path = ./. + "/kwin-${series}-${name}.patch";
            };
        in
        {
          patches = (old.patches or [ ]) ++ [
            (patch "fb-damage-clips")
            # When no layer changed (a cursor move), commit only the CRTC, so
            # dxgdrm does not send the unchanged primary plane as a frame.
            (patch "crtc-only-commit")
          ];
        }
      );
    }
  );

  # Hyprland's backend ignores new modes of a connector that stays connected,
  # so Hyprland does not follow the viewer's window size. Backport of main of
  # github.com/weaselway/aquamarine, picked by aquamarine's version.
  aquamarine = prev.aquamarine.overrideAttrs (old: {
    patches = (old.patches or [ ]) ++ [
      (builtins.path {
        name = "aquamarine-mode-changes.patch";
        path =
          if lib.versionOlder old.version "0.11" then
            ./aquamarine-0.10-mode-changes.patch
          else
            ./aquamarine-0.11-mode-changes.patch;
      })
    ];
  });

  # Hyprland tests a larger mode with the last frame's smaller buffer, which
  # dxgdrm rejects, so it could not grow. Backport of main of
  # github.com/weaselway/Hyprland, picked by Hyprland's version.
  # The second patch commits the buffer on screen again when nothing was
  # damaged, so a cursor move does not send a full frame to the viewer. It
  # exists for 0.53, 0.55 and 0.57, from the fork's weaselway-0.5x branches.
  hyprland = prev.hyprland.overrideAttrs (
    old:
    let
      minor = lib.versions.majorMinor old.version;
    in
    {
      patches =
        (old.patches or [ ])
        ++ [
          (builtins.path {
            name = "hyprland-modeset-buffer-size.patch";
            path =
              if lib.versionOlder old.version "0.56" then
                ./hyprland-0.55-modeset-buffer-size.patch
              else if lib.versionOlder old.version "0.57" then
                ./hyprland-0.56-modeset-buffer-size.patch
              else
                ./hyprland-0.57-modeset-buffer-size.patch;
          })
        ]
        ++ lib.optional (builtins.elem minor [ "0.53" "0.55" "0.57" ]) (builtins.path {
          name = "hyprland-front-buffer-recommit.patch";
          path = ./. + "/hyprland-${minor}-front-buffer-recommit.patch";
        });
    }
  );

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

    # dxgdrm_drm.h lives with the module.
    makeFlags = [
      "DXGDRM_INCLUDE=${dxgdrm}"
      "PREFIX=${placeholder "out"}"
    ];
  };

  # sdl-freerdp.exe and its DLLs, cross-compiled by the freerdp flake.
  weaselway-viewer = freerdp.packages.${final.stdenv.buildPlatform.system}.sdl-freerdp;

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
