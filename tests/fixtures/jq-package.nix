{
  lib,
  stdenv,
  fetchurl,
  autoreconfHook,
  oniguruma,
  libiconv,
}:

stdenv.mkDerivation (finalAttrs: {
  pname = "jq";
  version = "1.7.1";

  src = fetchurl {
    url = "https://github.com/jqlang/jq/releases/download/jq-${finalAttrs.version}/jq-${finalAttrs.version}.tar.gz";
    hash = "sha256-R1k8f00000000000000000000000000000000000000=";
  };

  outputs = [
    "bin"
    "doc"
    "man"
    "dev"
    "lib"
  ];

  nativeBuildInputs = [ autoreconfHook ];
  buildInputs = [ oniguruma ] ++ lib.optionals stdenv.hostPlatform.isDarwin [ libiconv ];

  passthru.tests = {
    version = "0.0.0-test";
  };

  meta = {
    description = "Lightweight and flexible command-line JSON processor";
    homepage = "https://jqlang.github.io/jq/";
  };
})
