// SPDX-License-Identifier: GPL-3.0-or-later
// libwindows-disks.jni.so, for cn.classfun.auxos.launcher.windows.root.WindowsDisks in the root service. Text goes
// through as UTF-8 bytes: JNI's own strings are modified UTF-8, which file names need not survive.
#include "host/service.h"
#include <jni.h>
#include <memory>
#include <mutex>

namespace {
std::mutex lock;
std::unique_ptr<droidvm::WindowsDisks> service; // for as long as the process runs

std::string bytes(JNIEnv* env, jbyteArray array) {
    std::string text(size_t(env->GetArrayLength(array)), '\0');
    env->GetByteArrayRegion(array, 0, jsize(text.size()), reinterpret_cast<jbyte*>(text.data()));
    return text;
}
}

extern "C" JNIEXPORT void JNICALL Java_cn_classfun_auxos_launcher_windows_root_WindowsDisks_open(
    JNIEnv* env, jclass, jbyteArray tool, jbyteArray data, jbyteArray app, jbyteArray drivers, jbyteArray disks) {
    try {
        const std::lock_guard guard(lock);
        if (!service)
            service = std::make_unique<droidvm::WindowsDisks>(droidvm::WindowsDisksPaths{
                bytes(env, tool), bytes(env, data), bytes(env, app), bytes(env, drivers), bytes(env, disks)});
    } catch (const std::exception& error) {
        env->ThrowNew(env->FindClass("java/io/IOException"), error.what());
    }
}

extern "C" JNIEXPORT jbyteArray JNICALL Java_cn_classfun_auxos_launcher_windows_root_WindowsDisks_request(
    JNIEnv* env, jclass, jbyteArray request, jint opened) {
    droidvm::Fd file(opened);
    droidvm::WindowsDisks* to;
    {
        const std::lock_guard guard(lock);
        to = service.get();
    }
    if (!to) {
        env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), "not open");
        return nullptr;
    }
    const auto answer = to->request(bytes(env, request), std::move(file));
    const auto array = env->NewByteArray(jsize(answer.size()));
    if (array) env->SetByteArrayRegion(array, 0, jsize(answer.size()), reinterpret_cast<const jbyte*>(answer.data()));
    return array;
}
