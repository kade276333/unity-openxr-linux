// libUnityOpenXR.so stub, installed into the Linux editor's built-in com.unity.modules.xr
// package so Unity has a "UnityOpenXR" plugin for the Linux editor without touching projects.
//
// It has no code of its own beyond a constructor: its only DT_NEEDED entry is
// libUnityOpenXR-real.so, the patched Android build matching the project's OpenXR package
// version, found through LD_LIBRARY_PATH set by the editor wrapper. dlsym() on this stub
// searches its dependencies, so UnityPluginLoad and every DllImport resolve to the real one.
//
// The Android build expects JNI_OnLoad to have run with a JavaVM before anything else, so
// the constructor calls it with a fake VM whose functions all succeed and return nothing.

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

static intptr_t jni_nop(void) { return 0; }

static void *fake_env_table[300];
static void **fake_env = fake_env_table;

static int vm_get_env(void *vm, void **env, int version) {
    (void)vm; (void)version;
    if (env) *env = &fake_env;
    return 0;
}

static int vm_attach(void *vm, void **env, void *args) {
    (void)vm; (void)args;
    if (env) *env = &fake_env;
    return 0;
}

static int vm_ok(void *vm) { (void)vm; return 0; }

// JNIInvokeInterface: 3 reserved, DestroyJavaVM, AttachCurrentThread, DetachCurrentThread,
// GetEnv, AttachCurrentThreadAsDaemon.
static void *fake_vm_table[8] = {
    NULL, NULL, NULL, (void *)vm_ok, (void *)vm_attach, (void *)vm_ok, (void *)vm_get_env, (void *)vm_attach,
};
static void **fake_vm = fake_vm_table;

__attribute__((constructor)) static void uox_stub_init(void) {
    for (unsigned i = 0; i < sizeof fake_env_table / sizeof *fake_env_table; i++)
        fake_env_table[i] = (void *)jni_nop;

    void *real = dlopen("libUnityOpenXR-real.so", RTLD_NOW | RTLD_NOLOAD);
    int (*jni_on_load)(void *, void *) = real ? (int (*)(void *, void *))dlsym(real, "JNI_OnLoad") : NULL;
    if (jni_on_load)
        jni_on_load(&fake_vm, NULL);
    else
        fprintf(stderr, "[unity-openxr-linux] libUnityOpenXR-real.so not loaded; OpenXR unavailable\n");
    if (real) dlclose(real);
}
