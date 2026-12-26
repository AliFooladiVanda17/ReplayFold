use std::env;
use std::path::PathBuf;

fn main() {
    println!("cargo:rerun-if-env-changed=REPLAYFOLD_LIB_DIR");
    println!("cargo:rerun-if-env-changed=REPLAYFOLD_STATIC");
    if let Ok(dir) = env::var("REPLAYFOLD_LIB_DIR") {
        let p = PathBuf::from(&dir);
        println!("cargo:rustc-link-search=native={}", p.display());
    }
    if env::var("REPLAYFOLD_STATIC").as_deref() == Ok("1") {
        // Static linking requires replayfold_core plus the platform C++ runtime
        // (and pthread/rt on Linux, passed via RUSTFLAGS if not linked automatically).
        println!("cargo:rustc-link-lib=static=replayfold_c_static");
        println!("cargo:rustc-link-lib=static=replayfold_core");
    } else {
        println!("cargo:rustc-link-lib=dylib=replayfold_c");
    }
}
