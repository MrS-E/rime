{
  description = "Minimal GNU hello flake";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs = { self, nixpkgs }:
    let
      pkgs = nixpkgs.legacyPackages.aarch64-darwin;
    in {
      packages.aarch64-darwin.default = pkgs.stdenv.mkDerivation rec {
        pname = "hello";
        version = "2.12.1";

        src = pkgs.fetchurl {
          url = "mirror://gnu/hello/hello-${version}.tar.gz";
          hash = "sha256-DDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDD=";
        };
      };
    };
}
