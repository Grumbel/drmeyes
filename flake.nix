{
  description = "drmeyes - an xeyes clone for DRM";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    flake-utils.url = "github:numtide/flake-utils";
  };

  outputs = { self, nixpkgs, flake-utils }:
    flake-utils.lib.eachSystem [ "x86_64-linux" "aarch64-linux" ] (system:
      let
        pkgs = import nixpkgs { inherit system; };
      in
      {
        packages.default = pkgs.stdenv.mkDerivation {
          pname = "drmeyes";
          version = "0.1.0";

          src = ./.;

          nativeBuildInputs = [ pkgs.cmake pkgs.pkg-config ];

          buildInputs = [ pkgs.libdrm ];

          meta = with pkgs.lib; {
            description = "xeyes clone for DRM, no X11/Wayland";
            license = licenses.mit;
            platforms = platforms.linux;
            mainProgram = "drmeyes";
          };
        };

        apps.default = {
          type = "app";
          program = "${self.packages.${system}.default}/bin/drmeyes";
        };

        devShells.default = pkgs.mkShell {
          packages = [ pkgs.cmake pkgs.gcc pkgs.gdb pkgs.ninja ];

          shellHook = ''
            echo "drmeyes dev shell. Build with:"
            echo "  cmake -B build -G Ninja && cmake --build build"
            echo "Run with sudo from a real VT (Ctrl+Alt+F3 etc), not over SSH/X:"
            echo "  sudo ./build/drmeyes"
          '';
        };
      });
}
