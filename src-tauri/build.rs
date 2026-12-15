fn main() {
    // tauri-build embeds its manifest only into the app binary. Unit-test
    // binaries link the same tao/TaskDialogIndirect code, so they need the
    // Common Controls v6 manifest too; embed one manifest into every target
    // instead of linking a second one next to tauri-build's.
    let windows = std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("windows");
    let attributes = if windows {
        tauri_build::Attributes::new()
            .windows_attributes(tauri_build::WindowsAttributes::new_without_app_manifest())
    } else {
        tauri_build::Attributes::default()
    };
    tauri_build::try_build(attributes).expect("failed to run tauri-build");

    if windows {
        let manifest = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("windows")
            .join("app.manifest");
        // tauri-build already emits rerun-if-changed for tauri.conf.json, which
        // turns off Cargo's default "rerun on any package change"; without this
        // line edits to the manifest would keep linking the stale .res.
        println!("cargo:rerun-if-changed={}", manifest.display());
        let manifest = manifest.to_string_lossy().replace('\\', "/");
        let rc = std::path::PathBuf::from(std::env::var("OUT_DIR").unwrap()).join("app-manifest.rc");
        std::fs::write(&rc, format!("1 24 \"{manifest}\"\n")).unwrap();
        embed_resource::compile_for_everything(rc, embed_resource::NONE)
            .manifest_required()
            .unwrap();
    }
}
