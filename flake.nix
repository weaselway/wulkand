{
  description = "wulkan: Venus and Zink in WSL2 on the Windows Vulkan driver";

  # The kernel trees, the module builder and nixpkgs come through dxgdrm, whose
  # display the driver shares.
  inputs = {
    # shortcut: the branch with the parts wulkan needs, back to main after its merge.
    dxgdrm.url = "github:weaselway/dxgdrm?ref=weaselway/wulkan";
    nixpkgs.follows = "dxgdrm/nixpkgs";
  };

  outputs =
    {
      self,
      nixpkgs,
      dxgdrm,
    }:
    let
      inherit (nixpkgs) lib;
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system};
      mingw = pkgs.pkgsCross.mingwW64;
      inherit (dxgdrm.inputs) wsl-kernel;

      # wulkan.ko for one kernel, next to the DRM modules that kernel lacks.
      # Laid out like dxgdrm's package: `modprobe -d <package> wulkan`.
      module =
        release:
        let
          args = dxgdrm.lib.moduleArgs release;
        in
        wsl-kernel.legacyPackages.${system}.mkModules (
          args
          // {
            pname = "wulkan";
            preBuild = args.preBuild + ''
              cp -r ${./proto} proto
            '';
            external = pkgs.runCommand "wulkan-kmod-source" { } ''
              cp -r ${./kmod} $out
              chmod u+w $out
              mkdir $out/dxgdrm
              cp ${dxgdrm}/dxgdrm_*.[ch] $out/dxgdrm/
            '';
            install = map (ko: if ko == "M/dxgdrm.ko" then "M/wulkan.ko" else ko) args.install;
            postInstall = ''
              for ko in $out/lib/modules/*/extra/*.ko; do
                objcopy --remove-section=.BTF --remove-section=.BTF.base "$ko"
              done
              install -Dm644 ${./kmod/99-wulkan.rules} $out/lib/udev/rules.d/99-wulkan.rules
            '';
          }
        );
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
              ./third_party
            ];
          };
          nativeBuildInputs = [ pkgs.python3 ];
          buildInputs = [ mingw.windows.pthreads ];
          makeFlags = [
            "-C host"
            "VULKAN_HEADERS=${pkgs.vulkan-headers}/include"
          ];
          enableParallelBuilding = true;
          installPhase = "install -D build/host/wulkan-host.exe $out/bin/wulkan-host.exe";
        };
      };
    };
}
