#include "android_usb.hpp"
#include "d5100_ptp_usb.h"
#include <jni.h>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace {

constexpr jint CAPTURE_OK           = 0;
constexpr jint CAPTURE_CANCELLED    = 1;
constexpr jint CAPTURE_MISSED_FRAME = 2;

// One device lease. No address, command, file or firmware parameter crosses JNI.
struct Session {
    AndroidUsbTransport transport;
    frelit::D5100UsbHardware camera;

    Session(int fd, uint8_t ep_in, uint8_t ep_out, uint16_t pkt_in, uint16_t pkt_out)
        : transport(fd, ep_in, ep_out, pkt_in, pkt_out), camera(false) {
        camera.SetTransport(&transport);
    }
};

std::mutex gate;
std::unique_ptr<Session> current;

template <class F>
void guarded(JNIEnv* env, F body) {
    std::lock_guard<std::mutex> lock(gate);
    try {
        body();
    } catch (const std::exception& e) {
        if (!env->ExceptionCheck()) env->ThrowNew(env->FindClass("java/io/IOException"), e.what());
    } catch (...) {
        if (!env->ExceptionCheck()) env->ThrowNew(env->FindClass("java/io/IOException"), "D5100 USB failure");
    }
}

Session& session() {
    if (!current) throw std::runtime_error("D5100 closed");
    return *current;
}

void check(bool ok) {
    if (!ok) throw std::runtime_error(session().camera.LastError());
}

} // namespace

#define API(name) extern "C" JNIEXPORT void JNICALL Java_com_indigo_mobileobservatory_camera_frelit_FrelitNative_##name

API(open)(JNIEnv* env, jobject, jint fd, jint in, jint out, jint pi, jint po, jint gain) {
    guarded(env, [&] {
        if (current || fd < 0 || in != 0x81 || out != 0x02 || pi != 512 || po != 512)
            throw std::runtime_error("D5100 USB busy or unsupported endpoints");
        auto s = std::make_unique<Session>(fd, static_cast<uint8_t>(in), static_cast<uint8_t>(out), 512, 512);
        if (!s->camera.Open(gain)) throw std::runtime_error(s->camera.LastError());
        current = std::move(s);
    });
}

extern "C" JNIEXPORT jfloat JNICALL
Java_com_indigo_mobileobservatory_camera_frelit_FrelitNative_effectiveUs(JNIEnv*, jobject, jlong us) {
    return static_cast<jfloat>(frelit::ShutterFor(us / 1e6).seconds * 1e6);
}

API(heartbeat)(JNIEnv* env, jobject) {
    guarded(env, [] { check(session().camera.ExecReliable(5, 0, 0)); });
}

extern "C" JNIEXPORT jint JNICALL
Java_com_indigo_mobileobservatory_camera_frelit_FrelitNative_capture(
    JNIEnv* env, jobject, jlong us, jint gain, jobject cancelled, jint x, jint y, jint w, jint h, jbyteArray dst) {
    jint outcome = CAPTURE_CANCELLED;
    guarded(env, [&] {
        auto& s = session();
        if (!cancelled || !dst || w < 1 || h < 1 || w > frelit::MAIN_WIDTH ||
            h > frelit::MAIN_HEIGHT || env->GetArrayLength(dst) != w * h * 2)
            throw std::runtime_error("D5100 invalid capture buffer");
        jclass flag = env->GetObjectClass(cancelled);
        if (!flag) return;
        jmethodID get = env->GetMethodID(flag, "get", "()Z");
        if (!get) return;
        // Called synchronously by the integration & chunked download loops on this worker.
        auto stop = [&]() {
            return env->ExceptionCheck() || env->CallBooleanMethod(cancelled, get) == JNI_TRUE;
        };
        const auto timing = frelit::ShutterFor(us / 1e6);
        if (stop()) {
            outcome = CAPTURE_CANCELLED;
            return;
        }
        if (!s.camera.Integrate(timing, frelit::GainToApgc(gain), stop)) {
            const auto kind = s.camera.LastErrorKind();
            if (kind == frelit::HardwareError::Cancelled || stop()) {
                outcome = CAPTURE_CANCELLED;
                return;
            }
            if (kind == frelit::HardwareError::MissedFrame || kind == frelit::HardwareError::ArmMissed) {
                // Camera is cleanly back in PS06 idle; report recoverable miss without failing session.
                outcome = CAPTURE_MISSED_FRAME;
                return;
            }
            throw std::runtime_error(s.camera.LastError());
        }
        if (stop()) {
            outcome = CAPTURE_CANCELLED;
            return;
        }
        std::vector<uint16_t> data;
        if (!s.camera.ReadMainFrame(x, y, w, h, 1, timing.seconds, data, stop)) {
            if (s.camera.LastErrorKind() == frelit::HardwareError::Cancelled || stop()) {
                outcome = CAPTURE_CANCELLED;
                return;
            }
            throw std::runtime_error(s.camera.LastError());
        }
        if (stop()) {
            outcome = CAPTURE_CANCELLED;
            return;
        }
        if (data.size() != static_cast<size_t>(w) * static_cast<size_t>(h))
            throw std::runtime_error("Incomplete D5100 frame");
        env->SetByteArrayRegion(dst, 0, w * h * 2, reinterpret_cast<const jbyte*>(data.data()));
        outcome = CAPTURE_OK;
    });
    return outcome;
}

API(close)(JNIEnv* env, jobject) {
    guarded(env, [] { current.reset(); });
}
