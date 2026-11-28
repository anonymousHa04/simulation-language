use std::path::Path;

fn main() {
    // protoc: honour $PROTOC, else use Homebrew's.
    if std::env::var_os("PROTOC").is_none() && Path::new("/opt/homebrew/bin/protoc").exists() {
        std::env::set_var("PROTOC", "/opt/homebrew/bin/protoc");
    }
    let proto_dir = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../../proto");
    let proto = proto_dir.join("bench.proto");
    println!("cargo:rerun-if-changed={}", proto.display());
    tonic_prost_build::configure()
        .compile_protos(&[proto], &[proto_dir])
        .expect("compile bench.proto");
}
