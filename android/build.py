"""Build the arm64 OTG SDK using the checked-in v1.3.0 driver and firmware."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile
import zlib

android = Path(__file__).resolve().parent
source = android.parent
out = android / "build"
sdk = out / "sdk-1.3.0"
glue = android / "cpp"
windows = sys.platform == "win32"


def tool(name):
    home = os.environ.get("JAVA_HOME")
    if home:
        return Path(home) / "bin" / (name + (".exe" if windows else ""))
    return name


def build_aar(library, notices, platform):
    jar = platform / "android.jar"
    if not jar.is_file():
        raise SystemExit(f"Missing {jar}. Set ANDROID_HOME or pass --platform.")
    target = out / "frelit-d5100-1.3.0.aar"
    with tempfile.TemporaryDirectory(dir=out) as work:
        work = Path(work)
        classes = work / "classes"
        classes.mkdir()
        subprocess.run([tool("javac"), "--release", "8", "-encoding", "UTF-8",
                        "-cp", jar, "-d", classes, *sorted((android / "java").glob("*.java"))],
                       check=True)
        with zipfile.ZipFile(work / "classes.jar", "w", zipfile.ZIP_DEFLATED) as z:
            for file in sorted(classes.rglob("*.class")):
                z.write(file, file.relative_to(classes).as_posix())
        with zipfile.ZipFile(work / target.name, "w", zipfile.ZIP_DEFLATED) as z:
            z.write(android / "AndroidManifest.xml", "AndroidManifest.xml")
            z.write(android / "consumer-rules.pro", "proguard.txt")
            z.write(work / "classes.jar", "classes.jar")
            z.write(notices, "assets/" + notices.name)
            z.write(library, "jni/arm64-v8a/" + library.name)
            z.writestr("R.txt", "")
        (work / target.name).replace(target)
    print(target)


def checked(name, sha):
    # Normalize Git's autocrlf conversion before comparing the tracked sources.
    data = (source / name).read_bytes().replace(b"\r\n", b"\n")
    if hashlib.sha256(data).hexdigest() != sha:
        raise ValueError(f"Unexpected FReLIT revision: {name}")
    return data


def build(args):
    if windows:
        default_sdk = Path.home() / "AppData/Local/Android/Sdk"
        host = "windows-x86_64"
    elif sys.platform == "darwin":
        default_sdk = Path.home() / "Library/Android/sdk"
        host = "darwin-x86_64"
    else:
        default_sdk = Path.home() / "Android/Sdk"
        host = "linux-x86_64"
    home = Path(os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT") or default_sdk)
    ndk = Path(os.environ.get("ANDROID_NDK_HOME") or home / "ndk/25.1.8937393")
    tools = ndk / "toolchains/llvm/prebuilt" / host / "bin"
    clang = tools / ("clang++.exe" if windows else "clang++")
    if not clang.is_file():
        raise SystemExit(f"Missing {clang}. Set ANDROID_NDK_HOME.")
    out.mkdir(parents=True, exist_ok=True)
    sys.path.insert(0, str(source / "firmware"))
    from build_payload import build_blob

    header = checked("indi/d5100_ptp_usb.h", "d5ee898e5e612f49f4249b90fbfc2ceb5298ca597b9b20e3e02fbfcd1c31e9bf")
    driver = checked("indi/d5100_ptp_usb.cpp", "9b7747a59ad412f7a8a6074bb1125fe1f3e46b8d437090d65318fe9ec2596629")
    image, _, _ = build_blob()
    if (hashlib.sha256(image).hexdigest() != "185d283bd841eb691c6dad3607db060cd3de43003482c6fec6f5b2f978cd2568"
            or zlib.crc32(image) != 0x3CA90A1A):
        raise ValueError("FReLIT 1.3.0 camera program mismatch")
    notice = (source / "LICENSE").read_text(encoding="utf-8")
    h = header.decode()
    c = driver.decode()
    h = h.replace("    void SetPayloadPath", """    void SetAndroidPort(libusb_device_handle* port) { android_port_ = port; }
    void SetPayloadPath""").replace("    libusb_context* usb_ctx_", """    libusb_device_handle* android_port_ = nullptr;
    libusb_context* usb_ctx_""")
    c = c.replace("#include <libusb-1.0/libusb.h>", '#include "android_usb.hpp"')

    def section(start, end, body):
        nonlocal c
        a = c.index(start)
        b = c.index(end, a + len(start))
        c = c[:a] + body + "\n" + c[b:]

    # Keep the vendor camera protocol and model/firmware safeguards unchanged.
    # No runtime firmware path, raw device commands or arbitrary file arguments.
    section("    std::string ppath =", "        // Guard against installing", """
    {
    static constexpr uint8_t bundled[] = {""" + ",".join(map(str, image)) + """};
    static_assert(sizeof(bundled) == PAYLOAD_SIZE);
    payload_.assign(bundled, bundled + sizeof(bundled));""")
    section("bool D5100UsbHardware::UsbOpenDevice()", "bool D5100UsbHardware::SendContainer", """
bool D5100UsbHardware::UsbOpenDevice() {
    if (!android_port_) return false;
    usb_dev_ = android_port_;
    ep_in_ = usb_dev_->in;
    ep_out_ = usb_dev_->out;
    max_pkt_in_ = usb_dev_->inPacket;
    max_pkt_out_ = usb_dev_->outPacket;
    return true;
}
void D5100UsbHardware::UsbCloseDevice() {
    usb_dev_ = nullptr;
    session_open_ = false;
}
""")
    section("ShutterTiming ShutterFor(", "int64_t NowMs()", """
ShutterTiming ShutterFor(double seconds) {
    ShutterTiming t{};
    t.packet = ::frelit_shutter(seconds, &t.seconds, &t.hold_ms);
    return t;
}
uint32_t GainToApgc(int gain) { return ::frelit_gain(gain); }
double ThermToC(uint32_t raw) { return ::frelit_temperature(raw); }
""")
    section("void D5100UsbHardware::MakeMockFrame(", "bool D5100UsbHardware::ReadMainFrame", "")
    section("        MakeMockFrame(", "    std::vector<uint8_t> raw;", "        return false;\n    }")
    section("    out.assign(static_cast<size_t>(num_x)", "} // namespace frelit", """
    if (bin != 1) return false;
    out.resize(static_cast<size_t>(num_x) * num_y);
    return ::frelit_unpack(raw.data(), raw.size(), start_x, num_x, num_y, out.data(), out.size());
}
""")
    c = c.replace("if (total < 12)", "if (total < 12 || total > 2*1024*1024)")
    c = c.replace("        sent +=", '        if (xfer <= 0) { last_error_ = "Short USB write"; return false; }\n        sent +=')
    c = c.replace("        got_payload +=", '        if (n <= 0) { last_error_ = "Short USB read"; return false; }\n        got_payload +=')
    c = c.replace("        out.insert(out.end(), part.begin()", '        if (part.size() != chunk) { last_error_ = "Short D5100 block"; return false; }\n        out.insert(out.end(), part.begin()')
    (out / "d5100_ptp_usb.h").write_text(h, encoding="utf8")
    (out / "d5100_ptp_usb.cpp").write_text(c, encoding="utf8")
    # Keep the Rust source name in the binary identical to the tested Indigo build.
    subprocess.run(["rustc", "--edition=2024", "--target=aarch64-linux-android", "--crate-type=staticlib",
                    "-Cpanic=abort", "-O", "--remap-path-prefix=rust/lib.rs=app/src/main/rust/frelit_d5100/lib.rs",
                    "rust/lib.rs", "-o", out / "pixels.a"], cwd=android, check=True)
    lib = "libfrelit_d5100.so"
    subprocess.run([clang, "--target=aarch64-linux-android26", "-std=c++17", "-O2", "-static-libstdc++",
                    "-fvisibility=hidden", "-shared", "-I", out, "-I", glue, out / "d5100_ptp_usb.cpp",
                    glue / "frelit_jni.cpp", out / "pixels.a", "-Wl,--exclude-libs,ALL", "-Wl,--gc-sections",
                    "-Wl,-z,max-page-size=16384", "-Wl,-z,defs", "-Wl,-soname,"+lib,
                    "-llog", "-lz", "-ldl", "-lm", "-o", out / lib], check=True)
    dest = sdk / "jniLibs/arm64-v8a"
    dest.mkdir(parents=True, exist_ok=True)
    (sdk / "assets").mkdir(exist_ok=True)
    notices = sdk / "assets/THIRD_PARTY_FRELIT.txt"
    notices.write_text(
        "FReLIT-D5100-Main v1.3.0 https://github.com/Cubeastron/FReLIT-D5100-Main\n"
        "Required Notice: Copyright (c) 2026 Narrowcat (https://github.com/Narrowcat/FReLIT-CMOS)\n\n"
        + notice, encoding="utf8")
    nm = tools / ("llvm-nm.exe" if windows else "llvm-nm")
    symbols = subprocess.check_output([nm, "-D", "--defined-only", out / lib], text=True)
    exports = {line.split()[-1] for line in symbols.splitlines() if line.strip()}
    prefix = "Java_com_indigo_mobileobservatory_camera_frelit_FrelitNative_"
    for method in ("open", "effectiveUs", "heartbeat", "capture", "close"):
        if prefix + method not in exports:
            raise RuntimeError(f"Missing D5100 JNI method: {method}")
    (out / lib).replace(dest / lib)
    print(sdk)
    if not args.native_only:
        build_aar(dest / lib, notices, args.platform or home / "platforms/android-34")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--platform", type=Path, help="SDK platform folder containing android.jar")
    parser.add_argument("--native-only", action="store_true", help="skip Java and AAR packaging")
    build(parser.parse_args())
