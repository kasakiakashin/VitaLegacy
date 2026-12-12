// VitaLegacy - Cloud saves on Google Drive, Android bridge
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include "android_state.h"

#include <cloud_sync/google_drive.h>
#include <config/settings.h>
#include <emuenv/state.h>
#include <io/state.h>

#include <jni.h>

namespace {

// The sign-in and the savedata folder of the current user. Called before every request, since the
// user or the storage folder can change while the app runs.
EmuEnvState *prepare() {
    auto *emuenv = get_emuenv();
    if (!emuenv)
        return nullptr;
    cloud::set_paths(emuenv->config_path, emuenv->vita_fs_path / "ux0/user" / emuenv->io.user_id / "savedata");
    cloud::set_enabled(emuenv->cfg.cloud_save_gdrive);
    return emuenv;
}

} // namespace

extern "C" {

// [authState, phase, uploaded, downloaded, enabled]
// authState: 0 not configured, 1 signed out, 2 waiting for the browser, 3 signed in
// phase: 0 off, 1 idle, 2 syncing, 3 done, 4 failed
JNIEXPORT jintArray JNICALL
Java_org_vita3k_emulator_NativeLib_cloudGetState(JNIEnv *env, jclass) {
    auto *emuenv = prepare();
    const cloud::Status status = cloud::status();
    const jint values[5] = {
        static_cast<jint>(cloud::auth_state()),
        static_cast<jint>(status.phase),
        status.uploaded,
        status.downloaded,
        emuenv && emuenv->cfg.cloud_save_gdrive ? 1 : 0,
    };
    jintArray result = env->NewIntArray(5);
    env->SetIntArrayRegion(result, 0, 5, values);
    return result;
}

// [account name, sign-in error, sync error, last finished sync as time_t]
JNIEXPORT jobjectArray JNICALL
Java_org_vita3k_emulator_NativeLib_cloudGetDetails(JNIEnv *env, jclass) {
    prepare();
    const cloud::Status status = cloud::status();
    const std::string values[4] = {
        cloud::account_name(),
        cloud::auth_error(),
        status.error,
        std::to_string(status.finished_at),
    };
    jobjectArray result = env->NewObjectArray(4, env->FindClass("java/lang/String"), nullptr);
    for (int i = 0; i < 4; ++i) {
        jstring value = env->NewStringUTF(values[i].c_str());
        env->SetObjectArrayElement(result, i, value);
        env->DeleteLocalRef(value);
    }
    return result;
}

// The URL of Google's sign-in page, for the app to open in the browser (empty on failure)
JNIEXPORT jstring JNICALL
Java_org_vita3k_emulator_NativeLib_cloudStartSignIn(JNIEnv *env, jclass) {
    if (!prepare())
        return env->NewStringUTF("");
    return env->NewStringUTF(cloud::start_sign_in().c_str());
}

JNIEXPORT void JNICALL
Java_org_vita3k_emulator_NativeLib_cloudCancelSignIn(JNIEnv *, jclass) {
    cloud::cancel_sign_in();
}

JNIEXPORT void JNICALL
Java_org_vita3k_emulator_NativeLib_cloudSignOut(JNIEnv *, jclass) {
    if (prepare())
        cloud::sign_out();
}

JNIEXPORT void JNICALL
Java_org_vita3k_emulator_NativeLib_cloudSetEnabled(JNIEnv *, jclass, jboolean enabled) {
    auto *emuenv = get_emuenv();
    if (!emuenv)
        return;
    emuenv->cfg.cloud_save_gdrive = enabled == JNI_TRUE;
    config::save_current_config(emuenv->cfg, emuenv->config_path, {});
    prepare();
    if (emuenv->cfg.cloud_save_gdrive)
        cloud::sync_all_now();
}

JNIEXPORT void JNICALL
Java_org_vita3k_emulator_NativeLib_cloudSyncNow(JNIEnv *, jclass) {
    if (prepare())
        cloud::sync_all_now();
}

} // extern "C"
