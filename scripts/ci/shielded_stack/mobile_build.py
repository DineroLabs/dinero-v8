"""Build a normal mobile NodeCore slice and a separate regtest-only driver from the same sources."""
import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys

from native_build import arguments, stage
from stack import BACKEND, CORE, HERE, digest

sys.path.insert(0, str(CORE / "scripts/mobile"))
from package_nodecore_android import strip_and_check


def stage_release_sdk(source, manifest, out, platform_name, tools=None):
    """Seal the bytes Gradle must preserve. Keep symbols in the builder's original."""
    if digest(source) != manifest["sha256"] or manifest["platform"] != platform_name:
        raise ValueError("SDK differs from its build receipt")
    target = out / source.name
    shutil.copy2(source, target)
    if platform_name.startswith("android"):
        abi = {"android-arm64": "arm64-v8a", "android-x86_64": "x86_64"}[platform_name]
        strip_and_check(target, abi, tools)
        manifest = dict(manifest, library=str(target), unstripped_sha256=manifest["sha256"],
                        sha256=digest(target))
    (out / "nodecore-sdk.manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")


def build_driver(source, build, out, env, jobs, runtime):
    ffi = source / "src/nodecore/nodecore_ffi.cpp"
    original, cmake = ffi.read_bytes(), source / "src/nodecore/CMakeLists.txt"
    original_cmake = cmake.read_bytes()
    try:
        ffi.write_bytes((HERE / "mobile_profile.h").read_bytes() +
                        b"\n#define SelectParams SelectShieldedQualification\n" + original)
        driver_source = json.dumps(str(HERE / "mobile_driver.cpp"))
        if runtime is None:
            target = f"add_executable(shielded_wallet_driver {driver_source})"
            product = "shielded_wallet_driver"
        else:
            target = f"add_library(shielded_wallet_driver SHARED {driver_source})"
            product = "libshielded_wallet_driver.so"
        with cmake.open("a") as f:
            f.write(f'\n{target}\n'
                    'set_target_properties(shielded_wallet_driver PROPERTIES MACOSX_BUNDLE FALSE)\n'
                    'target_include_directories(shielded_wallet_driver PRIVATE "${CMAKE_SOURCE_DIR}/rust/orchard_backend/include")\n'
                    'target_link_libraries(shielded_wallet_driver PRIVATE nodecore_ffi jsoncpp_static dinero_orchard_backend)\n')
        subprocess.run(["cmake", "--build", build, "--target", "shielded_wallet_driver", "--parallel", jobs], env=env, check=True)
        driver, = (p for p in build.rglob(product) if p.is_file())
        subject = out / "regtest"
        subject.mkdir()
        shutil.copy2(driver, subject)
        if runtime is not None:
            shutil.copy2(build / "lib/libnodecore_ffi.so", subject)
            # Stage the C++ runtime with the native Android test libraries.
            shutil.copy2(runtime, subject)
    finally:
        ffi.write_bytes(original)
        cmake.write_bytes(original_cmake)
    return subject

def main():
    ap = argparse.ArgumentParser(description=__doc__)
    arguments(ap)
    ap.add_argument("--platform", required=True, choices=("ios-simulator", "ios-device", "android-x86_64", "android-arm64"))
    ap.add_argument("--ndk", type=Path)
    ap.add_argument("--release-only", action="store_true")
    a = ap.parse_args()
    env = stage(a)
    source, work, out = a.source.resolve(), a.work.resolve(), a.output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    build = work / "mobile"
    jobs = env.get("BUILD_JOBS", "4")
    cmd = ["python3", source / "scripts/mobile/build_nodecore_slice.py", "--platform", a.platform, "--build", build,
           "--openssl", a.openssl.resolve(), "--jobs", jobs]
    if a.platform.startswith("android"):
        if not a.ndk:
            raise ValueError("--ndk is required for Android")
        ndk = a.ndk.resolve()
        cmd += ["--ndk", ndk]
        host = "darwin-x86_64" if platform.system() == "Darwin" else "linux-x86_64"
        tools = ndk / "toolchains/llvm/prebuilt" / host / "bin"
        triple = "x86_64-linux-android" if a.platform.endswith("x86_64") else "aarch64-linux-android"
        cc = str(tools / (triple + "28-clang"))
        env.update({f"CARGO_TARGET_{triple.upper().replace('-', '_')}_LINKER": cc,
                    "CC_" + triple.replace("-", "_"): cc, "AR_" + triple.replace("-", "_"): str(tools / "llvm-ar"),
                    "ANDROID_NDK_HOME": str(ndk)})
    subprocess.run(cmd, env=env, check=True)
    manifest = json.loads((build / "nodecore-sdk.manifest.json").read_text())
    sdk = Path(manifest.get("library") or manifest["archive"])
    # The regtest build below can replace the original shared object.
    stage_release_sdk(sdk, manifest, out, a.platform, tools if a.platform.startswith("android") else None)
    runtime = tools.parent / "sysroot/usr/lib" / triple / "libc++_shared.so" if a.platform.startswith("android") else None
    if not a.release_only:
        build_driver(source, build, out, env, jobs, runtime)
    record(out, a.platform, a.variant, a.archive, source)

def record(out, platform_name, variant, archive, source):
    manifest = json.loads((out / "nodecore-sdk.manifest.json").read_text())
    sdk = out / Path(manifest.get("library") or manifest["archive"]).name
    (out / "build.json").write_text(json.dumps(dict(platform=platform_name, variant=variant,
        source=manifest["source_base"], archive_sha256=digest(archive), lock_sha256=digest(source / BACKEND / "Cargo.lock"),
        sdk_sha256=digest(sdk), regtest_binaries={p.name: digest(p) for p in sorted((out / "regtest").glob("*"))}),
        indent=2) + "\n")

if __name__ == "__main__":
    main()
