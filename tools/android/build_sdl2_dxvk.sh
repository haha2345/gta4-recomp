#!/usr/bin/env bash
# tools/android/build_sdl2_dxvk.sh
#
# Builds & stages:
#   - SDL2 (arm64-v8a: libSDL2.so, libSDL2.a, sdl2.pc, headers) -> build/android_arm64/deps/sdl2/
#   - dxvk-native 3.2.0 (arm64-v8a: libdxvk_d3d9.so + headers)   -> build/android_arm64/deps/dxvk/
#   - dxvk-native 3.2.0 (x86_64:    libdxvk_d3d9.so + headers)   -> build/deps_x64/dxvk/
#   - DirectXMath/Inc                                            -> build/deps_x64/DirectXMath/ & build/android_arm64/deps/DirectXMath/
#   - libadrenotools (source + arm64 libadrenotools.a)           -> build/android_arm64/deps/libadrenotools/
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

HOST_OS="$(uname -s)"
HOST_ARCH="$(uname -m)"
if [[ "${HOST_OS}" == "Darwin" ]]; then
    HOST_TAG="darwin-x86_64"
    DEFAULT_NDK="${HOME}/Library/Android/sdk/ndk/28.2.13676358"
    if [[ ! -d "${DEFAULT_NDK}" && -d "${HOME}/Library/Android/sdk/ndk" ]]; then
        DEFAULT_NDK="$(ls -1d "${HOME}/Library/Android/sdk/ndk/"* 2>/dev/null | sort -V | tail -n1 || true)"
    fi
    JOBS="${GTA4_JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 8)}"
else
    HOST_TAG="linux-x86_64"
    DEFAULT_NDK="/opt/android-ndk/current"
    JOBS="${GTA4_JOBS:-$(nproc 2>/dev/null || echo 16)}"
fi

NDK_HOME="${ANDROID_NDK_HOME:-${DEFAULT_NDK}}"
TOOLCHAIN_CMAKE="${NDK_HOME}/build/cmake/android.toolchain.cmake"
TOOLCHAIN_BIN="${NDK_HOME}/toolchains/llvm/prebuilt/${HOST_TAG}/bin"
READELF_BIN="${TOOLCHAIN_BIN}/llvm-readelf"
NM_BIN="${TOOLCHAIN_BIN}/llvm-nm"

BUILD_ROOT="${GTA4_BUILD_ROOT:-/tmp/gta4_deps_build}"
SDL2_SRC="${BUILD_ROOT}/SDL2"
DXVK_SRC="${BUILD_ROOT}/dxvk"
DXMATH_SRC="${BUILD_ROOT}/DirectXMath"
ADRENO_SRC="${BUILD_ROOT}/libadrenotools"

CROSS_FILE="${SCRIPT_DIR}/meson_dxvk_arm64.txt"
ANDROID_PATCHER="${SCRIPT_DIR}/apply_dxvk_android_patch.py"

DXVK_ONLY=0
for arg in "$@"; do
    case "${arg}" in
        --dxvk-only) DXVK_ONLY=1 ;;
    esac
done

DEPS_X64="${REPO_ROOT}/build/deps_x64"
DEPS_ARM64="${REPO_ROOT}/build/android_arm64/deps"

if [[ "${DXVK_ONLY}" == "1" ]]; then
    if [[ ! -f "${DXVK_SRC}/meson.build" ]]; then
        echo "[ERROR] --dxvk-only requires DXVK source at ${DXVK_SRC}" >&2
        exit 1
    fi
    if [[ ! -d "${DEPS_ARM64}/sdl2/lib/pkgconfig" ]]; then
        echo "[ERROR] --dxvk-only requires staged SDL2 at ${DEPS_ARM64}/sdl2" >&2
        exit 1
    fi
elif [[ ! -f "${SDL2_SRC}/CMakeLists.txt" || ! -f "${DXVK_SRC}/meson.build" || ! -d "${DXMATH_SRC}/Inc" || ! -f "${ADRENO_SRC}/CMakeLists.txt" ]]; then
    bash "${SCRIPT_DIR}/setup_third_party.sh"
fi

if [[ "${DXVK_ONLY}" != "1" ]]; then

echo "=== [1/5] Patching & Building SDL2 for Android arm64-v8a ==="
python3 - "${SDL2_SRC}/src/core/android/SDL_android.c" <<'PY'
import sys
from pathlib import Path

path = Path(sys.argv[1])
raw = path.read_bytes()
nl = "\r\n" if b"\r\n" in raw else "\n"
text = raw.decode("utf-8").replace("\r\n", "\n")

MARKER = "/* GTA4_ANDROID_NO_SDLACTIVITY_PATCH */"

def apply_hunk(src: str, name: str, old: str, new: str) -> str:
    if new in src:
        return src
    if old not in src:
        raise RuntimeError(f"Failed to locate patch hunk '{name}' in {path}")
    return src.replace(old, new, 1)

text = apply_hunk(
    text,
    "forward_decl_create_key_once",
    "/* Set local storage value */\nstatic int Android_JNI_SetEnv(JNIEnv *env)",
    f"{MARKER}\nstatic void Android_JNI_CreateKey_once(void);\n\n/* Set local storage value */\nstatic int Android_JNI_SetEnv(JNIEnv *env)",
)

text = apply_hunk(
    text,
    "get_env_create_key",
    """JNIEnv *Android_JNI_GetEnv(void)
{
    /* Get JNIEnv from the Thread local storage */
    JNIEnv *env = pthread_getspecific(mThreadKey);""",
    """JNIEnv *Android_JNI_GetEnv(void)
{
    /* Get JNIEnv from the Thread local storage */
    Android_JNI_CreateKey_once();
    JNIEnv *env = pthread_getspecific(mThreadKey);""",
)

text = apply_hunk(
    text,
    "setup_thread_create_key",
    """int Android_JNI_SetupThread(void)
{
    JNIEnv *env;
    int status;

    /* There should be a JVM */""",
    """int Android_JNI_SetupThread(void)
{
    JNIEnv *env;
    int status;

    Android_JNI_CreateKey_once();

    /* There should be a JVM */""",
)

text = apply_hunk(
    text,
    "register_methods_and_jni_onload",
    """static void register_methods(JNIEnv *env, const char *classname, JNINativeMethod *methods, int nb)
{
    jclass clazz = (*env)->FindClass(env, classname);
    if (!clazz || (*env)->RegisterNatives(env, clazz, methods, nb) < 0) {
        __android_log_print(ANDROID_LOG_ERROR, "SDL", "Failed to register methods of %s", classname);
        return;
    }
}

/* Library init */
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved)
{
    JNIEnv *env = NULL;

    mJavaVM = vm;""",
    """static void register_methods(JNIEnv *env, const char *classname, JNINativeMethod *methods, int nb)
{
    jclass clazz = (*env)->FindClass(env, classname);
    if (!clazz || (*env)->RegisterNatives(env, clazz, methods, nb) < 0) {
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
        }
        __android_log_print(ANDROID_LOG_WARN, "SDL", "Skipping optional JNI registration for %s", classname);
        return;
    }
}

/* Library init */
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved)
{
    JNIEnv *env = NULL;

    mJavaVM = vm;
    Android_JNI_CreateKey_once();""",
)

text = apply_hunk(
    text,
    "get_audio_devices_guard",
    """static void Android_JNI_GetAudioDevices(int *devices, int *length, int max_len, int is_input)
{
    JNIEnv *env = Android_JNI_GetEnv();
    jintArray result;

    if (is_input) {
        result = (*env)->CallStaticObjectMethod(env, mAudioManagerClass, midGetAudioInputDevices);
    } else {
        result = (*env)->CallStaticObjectMethod(env, mAudioManagerClass, midGetAudioOutputDevices);
    }

    *length = (*env)->GetArrayLength(env, result);

    *length = SDL_min(*length, max_len);

    (*env)->GetIntArrayRegion(env, result, 0, *length, devices);
}""",
    """static void Android_JNI_GetAudioDevices(int *devices, int *length, int max_len, int is_input)
{
    JNIEnv *env;
    jmethodID mid = is_input ? midGetAudioInputDevices : midGetAudioOutputDevices;
    jintArray result;

    *length = 0;
    if (!mAudioManagerClass || !mid) {
        return;
    }
    env = Android_JNI_GetEnv();
    if (!env) {
        return;
    }

    result = (*env)->CallStaticObjectMethod(env, mAudioManagerClass, mid);
    if (!result) {
        return;
    }

    *length = (*env)->GetArrayLength(env, result);

    *length = SDL_min(*length, max_len);

    (*env)->GetIntArrayRegion(env, result, 0, *length, devices);
    (*env)->DeleteLocalRef(env, result);
}""",
)

text = apply_hunk(
    text,
    "detect_devices_default_output",
    """    for (int i = 0; i < outputs_length; ++i) {
        int device_id = outputs[i];
        char device_name[64];
        SDL_snprintf(device_name, sizeof(device_name), "%d", device_id);
        SDL_Log("Adding output device with name %s", device_name);
        SDL_AddAudioDevice(SDL_FALSE, SDL_strdup(device_name), NULL, (void *)((size_t)device_id + 1));
    }
}""",
    """    for (int i = 0; i < outputs_length; ++i) {
        int device_id = outputs[i];
        char device_name[64];
        SDL_snprintf(device_name, sizeof(device_name), "%d", device_id);
        SDL_Log("Adding output device with name %s", device_name);
        SDL_AddAudioDevice(SDL_FALSE, SDL_strdup(device_name), NULL, (void *)((size_t)device_id + 1));
    }

    if (outputs_length == 0 && !mAudioManagerClass) {
        /* Register default output ("0" = AAUDIO_UNSPECIFIED) for direct AAudio without SDLAudioManager */
        SDL_AddAudioDevice(SDL_FALSE, "0", NULL, (void *)((size_t)1));
    }
}""",
)

text = apply_hunk(
    text,
    "audio_set_thread_priority_guard",
    """void Android_JNI_AudioSetThreadPriority(int iscapture, int device_id)
{
    JNIEnv *env = Android_JNI_GetEnv();
    (*env)->CallStaticVoidMethod(env, mAudioManagerClass, midAudioSetThreadPriority, iscapture, device_id);
}""",
    """void Android_JNI_AudioSetThreadPriority(int iscapture, int device_id)
{
    JNIEnv *env;
    if (!mAudioManagerClass || !midAudioSetThreadPriority) {
        return;
    }
    env = Android_JNI_GetEnv();
    if (!env) {
        return;
    }
    (*env)->CallStaticVoidMethod(env, mAudioManagerClass, midAudioSetThreadPriority, iscapture, device_id);
}""",
)

text = apply_hunk(
    text,
    "request_permission_guard",
    """SDL_bool Android_JNI_RequestPermission(const char *permission)
{
    JNIEnv *env = Android_JNI_GetEnv();
    jstring jpermission;
    const int requestCode = 1;""",
    """SDL_bool Android_JNI_RequestPermission(const char *permission)
{
    JNIEnv *env;
    jstring jpermission;
    const int requestCode = 1;

    if (!mActivityClass || !midRequestPermission) {
        return SDL_FALSE;
    }
    env = Android_JNI_GetEnv();
    if (!env) {
        return SDL_FALSE;
    }""",
)

out_bytes = text.replace("\n", nl).encode("utf-8")
if out_bytes != raw:
    path.write_bytes(out_bytes)
    print(f"[patch] Applied Android no-SDLActivity AAudio guards to {path}")
else:
    print(f"[patch] Android no-SDLActivity AAudio guards already present in {path}")
PY

python3 - "${SDL2_SRC}/src/audio/aaudio/SDL_aaudio.h" "${SDL2_SRC}/src/audio/aaudio/SDL_aaudio.c" <<'PY'
import sys
from pathlib import Path

def apply_hunk(path: Path, src: str, name: str, old: str, new: str) -> str:
    if new in src:
        return src
    if old not in src:
        raise RuntimeError(f"Failed to locate patch hunk '{name}' in {path}")
    return src.replace(old, new, 1)

h_path = Path(sys.argv[1])
h_raw = h_path.read_bytes()
h_nl = "\r\n" if b"\r\n" in h_raw else "\n"
h_text = h_raw.decode("utf-8").replace("\r\n", "\n")

h_text = apply_hunk(
    h_path, h_text, "aaudio_header_fields",
    """    int frame_size;
    int devid;
};""",
    """    int frame_size;
    int hw_frame_size;
    int devid;
    int needs_recover;
    SDL_AudioStream *resample_stream;
    Uint8 *resample_buf;
    int resample_buf_cap;
};""",
)

h_out = h_text.replace("\n", h_nl).encode("utf-8")
if h_out != h_raw:
    h_path.write_bytes(h_out)
    print(f"[patch] Applied AAudio reconnect fields to {h_path}")

c_path = Path(sys.argv[2])
c_raw = c_path.read_bytes()
c_nl = "\r\n" if b"\r\n" in c_raw else "\n"
c_text = c_raw.decode("utf-8").replace("\r\n", "\n")

c_text = apply_hunk(
    c_path, c_text, "aaudio_error_callback",
    """void aaudio_errorCallback(AAudioStream *stream, void *userData, aaudio_result_t error)
{
    LOGI("SDL aaudio_errorCallback: %d - %s", error, ctx.AAudio_convertResultToText(error));
}""",
    """void aaudio_errorCallback(AAudioStream *stream, void *userData, aaudio_result_t error)
{
    struct SDL_PrivateAudioData *private = (struct SDL_PrivateAudioData *)userData;
    (void)stream;
    LOGI("SDL aaudio_errorCallback: %d - %s", error, ctx.AAudio_convertResultToText(error));
    if (private && (error == AAUDIO_ERROR_DISCONNECTED ||
                    error == AAUDIO_ERROR_NO_SERVICE ||
                    error == AAUDIO_ERROR_INVALID_STATE)) {
        __atomic_store_n(&private->needs_recover, 1, __ATOMIC_RELEASE);
    }
}""",
)

c_text = apply_hunk(
    c_path, c_text, "aaudio_open_hw_frame_size",
    """    private->frame_size = this->spec.channels * (SDL_AUDIO_BITSIZE(this->spec.format) / 8);

    res = ctx.AAudioStream_requestStart(private->stream);""",
    """    private->frame_size = this->spec.channels * (SDL_AUDIO_BITSIZE(this->spec.format) / 8);
    private->hw_frame_size = private->frame_size;

    res = ctx.AAudioStream_requestStart(private->stream);""",
)

c_text = apply_hunk(
    c_path, c_text, "aaudio_close_free_resample",
    """static void aaudio_CloseDevice(_THIS)
{
    struct SDL_PrivateAudioData *private = this->hidden;
    aaudio_result_t res;
    LOGI(__func__);

    if (private->stream) {""",
    """static void aaudio_CloseDevice(_THIS)
{
    struct SDL_PrivateAudioData *private = this->hidden;
    aaudio_result_t res;
    LOGI(__func__);

    if (private->resample_stream) {
        SDL_FreeAudioStream(private->resample_stream);
        private->resample_stream = NULL;
    }
    if (private->resample_buf) {
        SDL_free(private->resample_buf);
        private->resample_buf = NULL;
        private->resample_buf_cap = 0;
    }

    if (private->stream) {""",
)

c_text = apply_hunk(
    c_path, c_text, "aaudio_rebuild_resample",
    """    {
        const aaudio_format_t fmt = ctx.AAudioStream_getFormat(hidden->stream);
        SDL_AudioFormat sdlfmt = (SDL_AudioFormat) 0;
        if (fmt == AAUDIO_FORMAT_PCM_I16) {
            sdlfmt = AUDIO_S16SYS;
        } else if (fmt == AAUDIO_FORMAT_PCM_FLOAT) {
            sdlfmt = AUDIO_F32SYS;
        }

        /* We handle this better in SDL3, but this _needs_ to match the previous stream for SDL2. */
        if ( (device->spec.freq != ctx.AAudioStream_getSampleRate(hidden->stream)) ||
             (device->spec.channels != ctx.AAudioStream_getChannelCount(hidden->stream)) ||
             (device->spec.format != sdlfmt) ) {
            LOGI("Didn't get an identical spec from AAudioStream during reopen!");
            ctx.AAudioStream_close(hidden->stream);
            hidden->stream = NULL;
            return SDL_SetError("Didn't get an identical spec from AAudioStream during reopen!");
        }
    }""",
    """    {
        const aaudio_format_t fmt = ctx.AAudioStream_getFormat(hidden->stream);
        const int hw_freq = ctx.AAudioStream_getSampleRate(hidden->stream);
        const int hw_ch = ctx.AAudioStream_getChannelCount(hidden->stream);
        SDL_AudioFormat sdlfmt = (SDL_AudioFormat) 0;
        if (fmt == AAUDIO_FORMAT_PCM_I16) {
            sdlfmt = AUDIO_S16SYS;
        } else if (fmt == AAUDIO_FORMAT_PCM_FLOAT) {
            sdlfmt = AUDIO_F32SYS;
        }
        if (sdlfmt == (SDL_AudioFormat) 0) {
            sdlfmt = device->spec.format;
        }

        if (hidden->resample_stream) {
            SDL_FreeAudioStream(hidden->resample_stream);
            hidden->resample_stream = NULL;
        }

        if ( (device->spec.freq != hw_freq) ||
             (device->spec.channels != hw_ch) ||
             (device->spec.format != sdlfmt) ) {
            LOGI("AAudio reopen spec changed (%uHz %uch -> %dHz %dch); enabling SDL_AudioStream resampler",
                 device->spec.freq, device->spec.channels, hw_freq, hw_ch);
            hidden->resample_stream = SDL_NewAudioStream(
                device->spec.format, device->spec.channels, device->spec.freq,
                sdlfmt, (Uint8)hw_ch, hw_freq);
            if (!hidden->resample_stream) {
                ctx.AAudioStream_close(hidden->stream);
                hidden->stream = NULL;
                return -1;
            }
            hidden->hw_frame_size = hw_ch * (SDL_AUDIO_BITSIZE(sdlfmt) / 8);
        } else {
            hidden->hw_frame_size = hidden->frame_size;
        }
    }""",
)

c_text = apply_hunk(
    c_path, c_text, "aaudio_recover_reset_devid",
    """static int RecoverAAudioDevice(SDL_AudioDevice *device)
{
    struct SDL_PrivateAudioData *hidden = device->hidden;
    AAudioStream *stream = hidden->stream;

    /* attempt to build a new stream, in case there's a new default device. */
    hidden->stream = NULL;
    ctx.AAudioStream_requestStop(stream);
    ctx.AAudioStream_close(stream);

    if (RebuildAAudioStream(device) < 0) {
        return -1;  // oh well, we tried.
    }

    return 0;
}


static void aaudio_PlayDevice(_THIS)
{
    struct SDL_PrivateAudioData *private = this->hidden;
    aaudio_result_t res;
    int64_t timeoutNanoseconds = 1 * 1000 * 1000; /* 8 ms */
    res = ctx.AAudioStream_write(private->stream, private->mixbuf, private->mixlen / private->frame_size, timeoutNanoseconds);
    if (res < 0) {
        LOGI("%s : %s", __func__, ctx.AAudio_convertResultToText(res));
        if (RecoverAAudioDevice(this) < 0) {
            return;  /* oh well, we went down hard. */
        }
    } else {
        LOGI("SDL AAudio play: %d frames, wanted:%d frames", (int)res, private->mixlen / private->frame_size);
    }""",
    """static int RecoverAAudioDevice(SDL_AudioDevice *device)
{
    struct SDL_PrivateAudioData *hidden = device->hidden;
    AAudioStream *stream = hidden->stream;

    /* Reset devid=0 (AAUDIO_UNSPECIFIED) so unplugged wired/BT headphones route to current default */
    hidden->stream = NULL;
    hidden->devid = 0;
    __atomic_store_n(&hidden->needs_recover, 0, __ATOMIC_RELEASE);
    if (stream) {
        ctx.AAudioStream_requestStop(stream);
        ctx.AAudioStream_close(stream);
    }

    if (RebuildAAudioStream(device) < 0) {
        return -1;  // oh well, we tried.
    }

    return 0;
}


static void aaudio_PlayDevice(_THIS)
{
    struct SDL_PrivateAudioData *private = this->hidden;
    aaudio_result_t res = 0;
    int64_t timeoutNanoseconds = 1 * 1000 * 1000; /* 8 ms */

    if (__atomic_exchange_n(&private->needs_recover, 0, __ATOMIC_ACQ_REL) != 0 || !private->stream) {
        if (RecoverAAudioDevice(this) < 0) {
            return;
        }
    }

    if (private->resample_stream && private->hw_frame_size > 0) {
        SDL_AudioStreamPut(private->resample_stream, private->mixbuf, private->mixlen);
        int avail = SDL_AudioStreamAvailable(private->resample_stream);
        if (avail >= private->hw_frame_size) {
            if (avail > private->resample_buf_cap) {
                Uint8 *nb = (Uint8 *)SDL_realloc(private->resample_buf, (size_t)avail);
                if (!nb) {
                    return;
                }
                private->resample_buf = nb;
                private->resample_buf_cap = avail;
            }
            int got = SDL_AudioStreamGet(private->resample_stream, private->resample_buf, avail);
            if (got >= private->hw_frame_size) {
                res = ctx.AAudioStream_write(private->stream, private->resample_buf,
                                             got / private->hw_frame_size, timeoutNanoseconds);
            }
        }
    } else {
        res = ctx.AAudioStream_write(private->stream, private->mixbuf,
                                     private->mixlen / private->frame_size, timeoutNanoseconds);
    }
    if (res < 0) {
        LOGI("%s : %s", __func__, ctx.AAudio_convertResultToText(res));
        if (RecoverAAudioDevice(this) < 0) {
            return;  /* oh well, we went down hard. */
        }
    } else {
        LOGI("SDL AAudio play: %d frames, wanted:%d frames", (int)res, private->mixlen / private->frame_size);
    }""",
)

c_text = apply_hunk(
    c_path, c_text, "aaudio_resume_flag_recover",
    """        if (private->stream) {
            aaudio_result_t res = ctx.AAudioStream_requestStart(private->stream);
            if (res != AAUDIO_OK) {
                LOGI("SDL Failed AAudioStream_requestStart %d", res);
                SDL_SetError("%s : %s", __func__, ctx.AAudio_convertResultToText(res));
            }
        }
        SDL_UnlockMutex(audioDevice->mixer_lock);""",
    """        if (private->stream) {
            aaudio_result_t res = ctx.AAudioStream_requestStart(private->stream);
            if (res != AAUDIO_OK) {
                LOGI("SDL Failed AAudioStream_requestStart %d", res);
                SDL_SetError("%s : %s", __func__, ctx.AAudio_convertResultToText(res));
                __atomic_store_n(&private->needs_recover, 1, __ATOMIC_RELEASE);
            }
        }
        SDL_UnlockMutex(audioDevice->mixer_lock);""",
)

c_out = c_text.replace("\n", c_nl).encode("utf-8")
if c_out != c_raw:
    c_path.write_bytes(c_out)
    print(f"[patch] Applied AAudio disconnect recovery & resampling patch to {c_path}")
else:
    print(f"[patch] AAudio disconnect recovery patch already present in {c_path}")
PY

SDL2_WORK="${BUILD_ROOT}/build_sdl2_arm64"
SDL2_STAGE="${BUILD_ROOT}/stage_arm64/sdl2"
rm -rf "${SDL2_WORK}" "${SDL2_STAGE}"
mkdir -p "${SDL2_WORK}" "${SDL2_STAGE}"

cmake -G Ninja \
    -S "${SDL2_SRC}" \
    -B "${SDL2_WORK}" \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_CMAKE}" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_shared \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="${SDL2_STAGE}" \
    -DCMAKE_C_FLAGS="-O3 -march=armv8.2-a+crypto+fp16" \
    -DSDL_SHARED=ON \
    -DSDL_STATIC=ON \
    -DSDL_TEST=OFF \
    -DSDL_AUDIO=ON \
    -DSDL_VULKAN=ON \
    -DSDL_AAUDIO=ON \
    -DSDL_OPENSLES=ON \
    -DSDL_JOYSTICK=ON \
    -DSDL_HIDAPI=ON \
    -DSDL_DISABLE_INSTALL_DOCS=ON

cmake --build "${SDL2_WORK}" -j "${JOBS}"
cmake --install "${SDL2_WORK}"

SDL2_PC="${SDL2_STAGE}/lib/pkgconfig/sdl2.pc"
if grep -q -- '-lSDL2main' "${SDL2_PC}"; then
    python3 -c "from pathlib import Path; p=Path('${SDL2_PC}'); p.write_text(p.read_text().replace('-lSDL2main ', '').replace('-lSDL2main', ''))"
fi

mkdir -p "${DEPS_ARM64}"
rm -rf "${DEPS_ARM64}/sdl2"
cp -a "${SDL2_STAGE}" "${DEPS_ARM64}/sdl2"
else
    SDL2_STAGE="${DEPS_ARM64}/sdl2"
fi

echo ""
echo "=== [2/5] Patching & Building dxvk-native 3.2.0 for Android arm64-v8a ==="
python3 "${ANDROID_PATCHER}" "${DXVK_SRC}"

DXVK_ARM_WORK="${BUILD_ROOT}/build_dxvk_arm64"
DXVK_ARM_STAGE="${BUILD_ROOT}/stage_arm64/dxvk"
rm -rf "${DXVK_ARM_WORK}" "${DXVK_ARM_STAGE}"
mkdir -p "${DXVK_ARM_WORK}" "${DXVK_ARM_STAGE}"

SDL2_PC_STAGE="${DXVK_ARM_WORK}/sdl2_pc"
mkdir -p "${SDL2_PC_STAGE}"
python3 - "${SDL2_STAGE}" "${SDL2_PC_STAGE}" <<'PY'
import sys
from pathlib import Path
sdl_dir = Path(sys.argv[1]).resolve()
out_dir = Path(sys.argv[2])
pc = (sdl_dir / "lib/pkgconfig/sdl2.pc").read_text()
lines = []
for ln in pc.splitlines():
    if ln.startswith("prefix="):
        lines.append(f"prefix={sdl_dir}")
    else:
        lines.append(ln)
(out_dir / "sdl2.pc").write_text("\n".join(lines) + "\n")
PY

EFFECTIVE_CROSS="${DXVK_ARM_WORK}/meson_dxvk_arm64_host.txt"
cat > "${EFFECTIVE_CROSS}" <<EOF
[binaries]
c = '${TOOLCHAIN_BIN}/aarch64-linux-android35-clang'
cpp = '${TOOLCHAIN_BIN}/aarch64-linux-android35-clang++'
ar = '${TOOLCHAIN_BIN}/llvm-ar'
strip = '${TOOLCHAIN_BIN}/llvm-strip'
pkg-config = 'pkg-config'

[built-in options]
c_args = ['-fPIC', '-O3', '-fomit-frame-pointer', '-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve', '-mtune=cortex-x4', '-D_GNU_SOURCE']
cpp_args = ['-fPIC', '-O3', '-fomit-frame-pointer', '-march=armv9.2-a+crypto+fp16+dotprod+rcpc3+i8mm+bf16+nosve', '-mtune=cortex-x4', '-D_GNU_SOURCE']
c_link_args = ['-llog', '-landroid']
cpp_link_args = ['-static-libstdc++', '-llog', '-landroid']

[properties]
needs_exe_wrapper = true

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
EOF

PKG_OVERLAY="${DXVK_ARM_WORK}/meson_sdl2_pkg.txt"
cat > "${PKG_OVERLAY}" <<EOF
[properties]
pkg_config_libdir = '${SDL2_PC_STAGE}'
EOF

(
    export PKG_CONFIG_LIBDIR="${SDL2_PC_STAGE}"
    unset PKG_CONFIG_PATH || true
    meson setup "${DXVK_ARM_WORK}" "${DXVK_SRC}" \
        --cross-file "${EFFECTIVE_CROSS}" \
        --cross-file "${PKG_OVERLAY}" \
        --buildtype=release \
        --prefix="${DXVK_ARM_STAGE}" \
        --libdir=lib \
        -Denable_d3d9=true \
        -Denable_dxgi=false \
        -Denable_d3d8=false \
        -Denable_d3d10=false \
        -Denable_d3d11=false \
        -Dnative_sdl2=enabled \
        -Dnative_sdl3=disabled \
        -Dnative_glfw=disabled \
        -Dnative_xcb=disabled \
        -Dnative_wayland=disabled
)
ninja -C "${DXVK_ARM_WORK}" -j "${JOBS}"
ninja -C "${DXVK_ARM_WORK}" install

rm -rf "${DEPS_ARM64}/dxvk"
cp -a "${DXVK_ARM_STAGE}" "${DEPS_ARM64}/dxvk"

if [[ "${DXVK_ONLY}" == "1" || "${HOST_OS}" == "Darwin" ]]; then
    echo "=== [5/5] Verifying dxvk-native ARM64 output ==="
    DXVK_ARM_SO="${DEPS_ARM64}/dxvk/lib/libdxvk_d3d9.so"
    file "${DXVK_ARM_SO}"
    "${READELF_BIN}" -h "${DXVK_ARM_SO}" | grep -E "Class:|Machine:"
    echo "Exported D3D9 symbols (arm64):"
    "${NM_BIN}" -D --defined-only "${DXVK_ARM_SO}" | grep -E ' Direct3DCreate9$| Direct3DCreate9Ex$| gta4_dxvk_set_pos_t_viewport$'
    echo "[OK] dxvk-native ARM64 staged cleanly."
    exit 0
fi

echo ""
echo "=== [3/5] Building dxvk-native 3.2.0 for Linux x86_64 ==="
DXVK_X64_WORK="${BUILD_ROOT}/build_dxvk_x64"
DXVK_X64_STAGE="${BUILD_ROOT}/stage_x64/dxvk"
rm -rf "${DXVK_X64_WORK}" "${DXVK_X64_STAGE}"
mkdir -p "${DXVK_X64_WORK}" "${DXVK_X64_STAGE}"

meson setup "${DXVK_X64_WORK}" "${DXVK_SRC}" \
    --buildtype=release \
    --prefix="${DXVK_X64_STAGE}" \
    --libdir=lib \
    -Denable_d3d9=true \
    -Denable_dxgi=false \
    -Denable_d3d8=false \
    -Denable_d3d10=false \
    -Denable_d3d11=false \
    -Dnative_sdl2=enabled \
    -Dnative_sdl3=disabled \
    -Dnative_glfw=disabled \
    -Dnative_xcb=disabled \
    -Dnative_wayland=disabled
ninja -C "${DXVK_X64_WORK}" -j "${JOBS}"
ninja -C "${DXVK_X64_WORK}" install

mkdir -p "${DEPS_X64}"
rm -rf "${DEPS_X64}/dxvk"
cp -a "${DXVK_X64_STAGE}" "${DEPS_X64}/dxvk"

echo ""
echo "=== [4/5] Staging DirectXMath/Inc (x64 & arm64) and libadrenotools (arm64) ==="
rm -rf "${DEPS_X64}/DirectXMath" "${DEPS_ARM64}/DirectXMath"
mkdir -p "${DEPS_X64}/DirectXMath" "${DEPS_ARM64}/DirectXMath"
cp -a "${DXMATH_SRC}/Inc" "${DEPS_X64}/DirectXMath/Inc"
cp -a "${DXMATH_SRC}/Inc" "${DEPS_ARM64}/DirectXMath/Inc"

ADRENO_WORK="${BUILD_ROOT}/build_adrenotools_arm64"
rm -rf "${ADRENO_WORK}"
mkdir -p "${ADRENO_WORK}"
cmake -G Ninja \
    -S "${ADRENO_SRC}" \
    -B "${ADRENO_WORK}" \
    -DCMAKE_TOOLCHAIN_FILE="${TOOLCHAIN_CMAKE}" \
    -DANDROID_ABI=arm64-v8a \
    -DANDROID_PLATFORM=android-29 \
    -DCMAKE_ANDROID_ARCH_ABI=arm64-v8a \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
cmake --build "${ADRENO_WORK}" -j "${JOBS}"

rm -rf "${DEPS_ARM64}/libadrenotools"
cp -a "${ADRENO_SRC}" "${DEPS_ARM64}/libadrenotools"
mkdir -p "${DEPS_ARM64}/libadrenotools/lib_arm64"
cp -f "${ADRENO_WORK}/libadrenotools.a" "${DEPS_ARM64}/libadrenotools/lib_arm64/libadrenotools.a"
cp -f "${ADRENO_WORK}/lib/linkernsbypass/liblinkernsbypass.a" "${DEPS_ARM64}/libadrenotools/lib_arm64/liblinkernsbypass.a"

echo ""
echo "=== [5/5] Verifying SDL2, dxvk-native, and libadrenotools outputs ==="
SDL2_SO="$(readlink -f "${DEPS_ARM64}/sdl2/lib/libSDL2.so")"
DXVK_ARM_SO="$(readlink -f "${DEPS_ARM64}/dxvk/lib/libdxvk_d3d9.so")"
DXVK_X64_SO="$(readlink -f "${DEPS_X64}/dxvk/lib/libdxvk_d3d9.so")"
ADRENO_A="${DEPS_ARM64}/libadrenotools/lib_arm64/libadrenotools.a"

file "${SDL2_SO}" "${DEPS_ARM64}/sdl2/lib/libSDL2.a" "${DXVK_ARM_SO}" "${DXVK_X64_SO}" "${ADRENO_A}"

"${READELF_BIN}" -h "${SDL2_SO}" | grep -E "Class:|Machine:"
"${READELF_BIN}" -h "${DXVK_ARM_SO}" | grep -E "Class:|Machine:"
readelf -h "${DXVK_X64_SO}" | grep -E "Class:|Machine:"
"${READELF_BIN}" -h "${ADRENO_A}" | grep "Machine:" | sort -u

echo "Exported D3D9 symbols (arm64):"
"${NM_BIN}" -D --defined-only "${DXVK_ARM_SO}" | grep -E ' Direct3DCreate9$| Direct3DCreate9Ex$'
echo "Exported D3D9 symbols (x86_64):"
nm -D --defined-only "${DXVK_X64_SO}" | grep -E ' Direct3DCreate9$| Direct3DCreate9Ex$'

echo "[OK] SDL2, dxvk-native, DirectXMath, and libadrenotools staged cleanly."
