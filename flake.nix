{
  description = "wulkan: Venus and Zink in WSL2 on the Windows Vulkan driver";

  # The kernel trees, the module builder and nixpkgs come through dxgdrm.
  inputs = {
    dxgdrm.url = "github:weaselway/dxgdrm";
    nixpkgs.follows = "dxgdrm/nixpkgs";
    # Venus for wulkan-host: upstream plus the Windows port.
    virglrenderer = {
      url = "github:weaselway/virglrenderer";
      flake = false;
    };
    # The version in virglrenderer's subprojects/venus-protocol.wrap.
    venus-protocol = {
      url = "git+https://gitlab.freedesktop.org/virgl/venus-protocol.git?ref=refs/tags/v1.1.3";
      flake = false;
    };
  };

  outputs =
    {
      self,
      nixpkgs,
      dxgdrm,
      virglrenderer,
      venus-protocol,
    }:
    let
      inherit (nixpkgs) lib;
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};
      mingw = pkgs.pkgsCross.mingwW64;
      inherit (dxgdrm.inputs) wsl-kernel;

      # The DRM modules that a kernel lacks, as in dxgdrm's flake.nix.
      # (lib.hasInfix overflows the stack on a file this size.)
      drmModules =
        release:
        let
          config = builtins.readFile (wsl-kernel.lib.kernelConfig release);
          has = re: builtins.length (builtins.split re config) > 1;
        in
        if has "\n# CONFIG_DRM is not set\n" then
          [
            "drivers/video/hdmi.ko"
            "drivers/gpu/drm/drm.ko"
            "drivers/gpu/drm/drm_kms_helper.ko"
          ]
        else if !has "\nCONFIG_DRM_KMS_HELPER=" then
          [ "drivers/gpu/drm/drm_kms_helper.ko" ]
        else
          [ ];

      # wulkan.ko for one kernel, next to those DRM modules. Laid out like dxgdrm's
      # package: `modprobe -d <package> wulkan`.
      module =
        release:
        let
          drm = drmModules release;
        in
        wsl-kernel.legacyPackages.${system}.mkModules {
          pname = "wulkan";
          version = "0-${release}";
          inherit release;
          patches = lib.optional (drm != [ ]) "${dxgdrm}/kernel-drm-as-modules.patch";
          preBuild =
            lib.optionalString (drm != [ ]) ''
              bash ${dxgdrm}/build-drm-modules.sh $makeFlags -j$NIX_BUILD_CORES
            ''
            + ''
              cp -r ${./proto} proto
            '';
          external = ./kmod;
          install = drm ++ [ "M/wulkan.ko" ];
          # BTF (type information for BPF) would refer to the rebuilt vmlinux, not WSL's.
          postInstall = ''
            for ko in $out/lib/modules/*/extra/*.ko; do
              objcopy --remove-section=.BTF --remove-section=.BTF.base "$ko"
            done
            install -Dm644 ${./kmod/99-wulkan.rules} $out/lib/udev/rules.d/99-wulkan.rules
          '';
        };
    in
    {
      packages.${system} = rec {
        default = wulkan;

        # Everything a distro needs.
        wulkan = pkgs.symlinkJoin {
          name = "wulkan";
          paths = [
            wulkan-modules
            wulkand
            wulkan-host
          ];
        };

        # For every WSL kernel dxgdrm knows; the loader picks `uname -r`'s.
        wulkan-modules = pkgs.symlinkJoin {
          name = "wulkan-modules";
          paths = map module dxgdrm.lib.kernelReleases;
        };

        wulkand = pkgs.stdenv.mkDerivation {
          name = "wulkand";
          src = lib.fileset.toSource {
            root = ./.;
            fileset = lib.fileset.unions [
              ./guest
              ./proto
            ];
          };
          makeFlags = [ "-C guest" ];
          installPhase = "install -D guest/wulkand $out/bin/wulkand";
        };

        # bin/wulkan-host.exe, for Windows.
        wulkan-host = mingw.stdenv.mkDerivation {
          name = "wulkan-host";
          src = lib.fileset.toSource {
            root = ./.;
            fileset = lib.fileset.unions [
              ./host
              ./proto
            ];
          };
          nativeBuildInputs = [ (pkgs.python3.withPackages (p: [ p.mako ])) ];
          buildInputs = [ mingw.windows.pthreads ];
          makeFlags = [
            "-C host"
            "VIRGLRENDERER=${virglrenderer}"
            "VENUS_PROTOCOL=${venus-protocol}"
          ];
          enableParallelBuilding = true;
          installPhase = ''
            install -D build/host/wulkan-host.exe $out/bin/wulkan-host.exe
            install -Dm644 ${virglrenderer}/COPYING $out/share/licenses/virglrenderer/COPYING
          '';
        };
      };
    };
}
