// The VR_* entry points sit under `#if 0` in openvr_capi.h, so src/openvr.rs declares them itself.
fn main() {
    let header = "vendor/openvr/openvr_capi.h";
    println!("cargo:rerun-if-changed={header}");
    let out = std::path::PathBuf::from(std::env::var("OUT_DIR").unwrap()).join("openvr.rs");
    bindgen::Builder::default()
        .header(header)
        .allowlist_type("VR_IVR(System|Input|Applications|Compositor|Screenshots|Overlay)_FnTable")
        .allowlist_type("TrackedDevicePose_t|InputSkeletalActionData_t|VRSkeletalSummaryData_t|VRBoneTransform_t")
        .allowlist_type("VRActiveActionSet_t|Compositor_CumulativeStats|Compositor_FrameTiming")
        .allowlist_type("ETrackedDeviceClass|ETrackedControllerRole|ETrackingUniverseOrigin|ETrackedDeviceProperty|EVRSkeletalTransformSpace")
        .allowlist_type("EVRSkeletalMotionRange|EVRSummaryType|EVRSceneApplicationState|EVRApplicationType|EVRInitError|EVRScreenshotError")
        .allowlist_var("IVR(System|Input|Applications|Compositor|Screenshots|Overlay)_Version|k_unMaxTrackedDeviceCount")
        .prepend_enum_name(false)
        .generate()
        .expect("bindgen on openvr_capi.h")
        .write_to_file(out)
        .unwrap();

    // The eye gaze driver loads into vrserver; -nostdlib++ with --no-undefined keeps libstdc++ out of it.
    let src = "driver/mcp_eyegaze.cpp";
    println!("cargo:rerun-if-changed={src}");
    println!("cargo:rerun-if-changed=vendor/openvr/openvr_driver.h");
    println!("cargo:rerun-if-env-changed=CXX");
    let so = std::path::PathBuf::from(std::env::var("OUT_DIR").unwrap()).join("driver_mcp_eyegaze.so");
    let cxx = std::env::var("CXX").unwrap_or_else(|_| "c++".into());
    let status = std::process::Command::new(&cxx)
        .args(["-std=c++17", "-O2", "-shared", "-fPIC", "-fvisibility=hidden", "-fno-exceptions", "-fno-rtti"])
        .args(["-fno-threadsafe-statics", "-nostdlib++", "-Wl,--no-undefined", "-Wall", "-Ivendor/openvr", src, "-o"])
        .arg(&so)
        .status()
        .unwrap_or_else(|e| panic!("cannot run the C++ compiler {cxx}: {e}; set CXX to a GCC 13+ or clang C++ compiler"));
    assert!(status.success(), "C++ compiler failed on {src}; set CXX to a GCC 13+ or clang C++ compiler");
}
