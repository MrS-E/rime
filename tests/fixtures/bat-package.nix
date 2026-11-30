{
  lib,
  rustPlatform,
  fetchFromGitHub,
  cmake,
  pkg-config,
  zlib,
}:

rustPlatform.buildRustPackage rec {
  pname = "bat";
  version = "0.26.1";

  src = fetchFromGitHub {
    owner = "sharkdp";
    repo = "bat";
    tag = "v${version}";
    hash = "sha256-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=";
  };

  cargoHash = "sha256-BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB=";

  nativeBuildInputs = [
    cmake
    pkg-config
  ];
  buildInputs = [ zlib ];

  postInstall = "echo done";

  meta = {
    description = "A cat(1) clone with wings";
    homepage = "https://github.com/sharkdp/bat";
  };
}
