{
  description = "weaselway: a GPU-accelerated Wayland desktop on WSL2, as a NixOS-WSL image";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.11";

    # For images that track nixos-unstable, see nixosConfigurations below.
    # The viewer and NixOS-WSL stay on the stable nixpkgs either way.
    nixpkgs-unstable.url = "github:NixOS/nixpkgs/nixos-unstable";

    nixos-wsl = {
      url = "github:nix-community/NixOS-WSL";
      inputs.nixpkgs.follows = "nixpkgs";
    };

    # Not following nixpkgs: its kernel trees (from wsl-kernel) pin their
    # own, so nixpkgs updates don't rebuild them.
    # shortcut: on this branch dxgdrm, wulkan and freerdp are checkouts next to
    # this one, their branches are not on GitHub. Elsewhere build with
    # --override-input <name> path:<checkout>. Back to URLs before a merge.
    dxgdrm.url = "git+file:///home/oliver/private/weaselway/dxgdrm?ref=weaselway/wulkan";

    # Vulkan on the Windows driver, for weaselway.wulkan.
    wulkan = {
      url = "git+file:///home/oliver/private/weaselway/wulkan?ref=weaselway/wulkan";
      inputs.dxgdrm.follows = "dxgdrm";
    };

    # The Windows viewer. git, not a tarball: its .gitattributes has eol=
    # rules, which Nix versions apply differently to GitHub tarballs, breaking
    # the hash. The mesa fork is fetched in nix/overlay.nix.
    freerdp = {
      url = "git+file:///home/oliver/private/weaselway/freerdp?ref=weaselway/wulkan&shallow=1";
      inputs.nixpkgs.follows = "nixpkgs";
    };
  };

  outputs =
    {
      self,
      nixpkgs,
      nixpkgs-unstable,
      nixos-wsl,
      dxgdrm,
      freerdp,
      wulkan,
    }:
    let
      inherit (nixpkgs) lib;

      forAllSystems =
        f: lib.genAttrs [ "x86_64-linux" "aarch64-linux" ] (system: f nixpkgs.legacyPackages.${system});

      # The same modules the image's own flake.nix imports, so nixos-rebuild
      # inside the distro rebuilds this system. The hostPlatform module stands
      # in for the hardware-configuration.nix written on first boot.
      image =
        pkgsFlake: system: configPath:
        pkgsFlake.lib.nixosSystem {
          modules = [
            nixos-wsl.nixosModules.default
            self.nixosModules.weaselway
            self.nixosModules.image
            (configPath + "/configuration.nix")
            {
              nixpkgs.hostPlatform = system;
              wsl.tarball.configPath = configPath;
            }
          ];
        };
    in
    {
      overlays.default = import ./nix/overlay.nix {
        inherit
          freerdp
          dxgdrm
          wulkan
          ;
      };

      nixosModules.weaselway = {
        imports = [
          ./nix/module.nix
          (import ./nix/bluetooth.nix { inherit (dxgdrm.inputs) wsl-kernel; })
        ];
        nixpkgs.overlays = [ self.overlays.default ];
      };
      nixosModules.default = self.nixosModules.weaselway;

      # Pins /etc/nixos/flake.lock to this commit, see nix/image-lock.nix.
      nixosModules.image = import ./nix/image-lock.nix { inherit self; };

      nixosConfigurations.wsl-gnome = image nixpkgs "x86_64-linux" ./nix/image-gnome;
      nixosConfigurations.wsl-plasma = image nixpkgs "x86_64-linux" ./nix/image-plasma;
      # For Windows on ARM.
      nixosConfigurations.wsl-gnome-arm64 = image nixpkgs "aarch64-linux" ./nix/image-gnome;
      nixosConfigurations.wsl-plasma-arm64 = image nixpkgs "aarch64-linux" ./nix/image-plasma;
      # CI builds these for the cache only; there are no unstable images.
      nixosConfigurations.wsl-gnome-unstable = image nixpkgs-unstable "x86_64-linux" ./nix/image-gnome;
      nixosConfigurations.wsl-plasma-unstable = image nixpkgs-unstable "x86_64-linux" ./nix/image-plasma;

      # Each system builds the image of its own architecture.
      packages = forAllSystems (
        pkgs:
        let
          suffix = lib.optionalString pkgs.stdenv.hostPlatform.isAarch64 "-arm64";
          gnome = self.nixosConfigurations."wsl-gnome${suffix}";
          plasma = self.nixosConfigurations."wsl-plasma${suffix}";
          # The packages are the same in every image of one architecture.
          wsl = gnome;
        in
        {
          weaselway-mesa = wsl.pkgs.weaselway-mesa;
          mutter = wsl.pkgs.mutter;
          weaselway-scripts = wsl.pkgs.weaselway-scripts;
          weaselway-viewer = wsl.pkgs.weaselway-viewer;
          weaselwayd = wsl.pkgs.weaselwayd;
          # The rest of what cache.nixos.org lacks, for CI to build in jobs of
          # their own before the images.
          dxgdrm-all = wsl.pkgs.weaselway-dxgdrm;
          gnome-shell = wsl.pkgs.gnome-shell;
          gnome-control-center = wsl.pkgs.gnome-control-center;
          kwin = wsl.pkgs.kdePackages.kwin;
          plasma-workspace = wsl.pkgs.kdePackages.plasma-workspace;
          plasma-desktop = wsl.pkgs.kdePackages.plasma-desktop;
          # sudo nix run .#tarballBuilder-gnome -> nixos.wsl
          tarballBuilder-gnome = gnome.config.system.build.tarballBuilder;
          tarballBuilder-plasma = plasma.config.system.build.tarballBuilder;
        }
        # wsl-bluetooth-<release>.tar.gz for distro/install.py, attached to
        # releases. arm64 kernels need none, see nix/bluetooth.nix.
        // lib.optionalAttrs (suffix == "") {
          wsl-bluetooth-tarballs =
            (import ./nix/bluetooth-modules.nix {
              inherit (dxgdrm.inputs) wsl-kernel;
              inherit (wsl) pkgs;
            }).tarballs;
        }
      );

      devShells = forAllSystems (pkgs: {
        default = pkgs.mkShell {
          inputsFrom = [ (pkgs.extend self.overlays.default).weaselwayd ];
          packages = with pkgs; [
            bash
            shellcheck
            git
          ];

          # dxgdrm_drm.h, for weaselwayd's Makefile.
          DXGDRM_INCLUDE = "${dxgdrm}";

          shellHook = ''
            echo "lint with: shellcheck --shell=bash \$(git ls-files '*.sh')"
            echo "build weaselwayd with: make -C weaselwayd"
          '';
        };
      });

      checks = forAllSystems (pkgs: {
        shellcheck = pkgs.runCommand "weaselway-shellcheck" { nativeBuildInputs = [ pkgs.shellcheck ]; } ''
          cd ${self}
          find . -name '*.sh' -print0 | xargs -0 shellcheck --shell=bash --severity=error
          touch $out
        '';
        usbipd-auto-attach = pkgs.runCommand "weaselway-usbipd-auto-attach" { } ''
          ${pkgs.python3}/bin/python3 -m doctest ${./libexec/usbipd-auto-attach.py}
          touch $out
        '';
        distro-install = pkgs.runCommand "weaselway-distro-install" { } ''
          ${pkgs.python3}/bin/python3 -m doctest ${self}/distro/install.py
          touch $out
        '';
      });
    };
}
