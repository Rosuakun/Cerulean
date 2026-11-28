// The on-device setup's entry points for Java (android/.../SetupService.java, in the app's ":setup" process): runs
// runtime/gamesetup.c's setup_run on the calling thread, with the folder the system's document picker gave as a
// FileSource (calls back into SafFolder.java on that same thread), the package and key files as descriptors.
//
// The runtime's own start (plat_init: it takes its paths from SDLActivity and truncates the game's lasrecomp.log) is
// not used: this process has no SDL activity. Its log is the one Java names (files/setup/setup.log).
#ifdef __ANDROID__
#include <jni.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../gamelib.h"
#include "../gamesetup.h"
#include "../paths.h"
#include "../platform.h"
#include "../rt.h"
#include "../settings.h"

// ------------------------------------------------------------------ the picked folder (SafFolder.java)
typedef struct {
    JNIEnv *env;
    jobject folder;
    jmethodID list, open;
} SafCtx;

// SafFolder.list(rel): "d\t<name>" or "f\t<size>\t<name>" per entry; null = not a folder
static bool saf_list(void *ctx, const char *rel, bool (*each)(void *arg, const FileEntry *e), void *arg) {
    SafCtx *c = ctx;
    JNIEnv *env = c->env;
    jstring jrel = (*env)->NewStringUTF(env, rel);
    jobjectArray items = (jobjectArray)(*env)->CallObjectMethod(env, c->folder, c->list, jrel);
    (*env)->DeleteLocalRef(env, jrel);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); return false; }
    if (!items) return false;
    jsize n = (*env)->GetArrayLength(env, items);
    bool go = true;
    for (jsize i = 0; i < n && go; i++) {
        jstring item = (jstring)(*env)->GetObjectArrayElement(env, items, i);
        const char *s = item ? (*env)->GetStringUTFChars(env, item, NULL) : NULL;
        if (s) {
            FileEntry e = {0};
            const char *tab = strchr(s, '\t');
            if (s[0] == 'd' && tab) {
                e.dir = true, e.name = tab + 1;
                go = each(arg, &e);
            } else if (s[0] == 'f' && tab) {
                char *end;
                e.size = strtoull(tab + 1, &end, 10);
                if (*end == '\t') e.name = end + 1, go = each(arg, &e);
            }
            (*env)->ReleaseStringUTFChars(env, item, s);
        }
        if (item) (*env)->DeleteLocalRef(env, item);
    }
    (*env)->DeleteLocalRef(env, items);
    return true;
}

static int saf_open(void *ctx, const char *rel) {
    SafCtx *c = ctx;
    JNIEnv *env = c->env;
    jstring jrel = (*env)->NewStringUTF(env, rel);
    jint fd = (*env)->CallIntMethod(env, c->folder, c->open, jrel);
    (*env)->DeleteLocalRef(env, jrel);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); return -1; }
    return fd;
}

// ------------------------------------------------------------------ SetupService's natives
static char *dup_string(JNIEnv *env, jstring s) {
    if (!s) return NULL;
    const char *c = (*env)->GetStringUTFChars(env, s, NULL);
    char *r = c ? strdup(c) : NULL;
    if (c) (*env)->ReleaseStringUTFChars(env, s, c);
    return r;
}

// Runs one setup (blocking: a worker thread). Returns its SETUP_* result. The descriptors (-1 = none) are the
// setup's: closed when it ends. dir: the staging folder; installed: a set-up game to rebuild the code of, or null.
JNIEXPORT jint JNICALL Java_dev_lgpe_port_SetupService_nativeRun(JNIEnv *env, jclass cls, jstring jlog, jstring jdata,
                                                                 jstring jkit, jstring jdir, jstring jinstalled,
                                                                 jobject folder, jint package_fd, jint keys_fd,
                                                                 jint title_keys_fd, jint jobs) {
    (void)cls;
    char *log = dup_string(env, jlog), *data = dup_string(env, jdata), *kit = dup_string(env, jkit),
         *dir = dup_string(env, jdir), *installed = dup_string(env, jinstalled);
    if (log && freopen(log, "w", stderr)) dup2(STDERR_FILENO, STDOUT_FILENO);
    setvbuf(stderr, NULL, _IOLBF, 0);
    setenv("LARECOMP_DATA_ROOT", data, 1);
    rt_paths_init();  // (the data root, the native library folder for rt_resource)
    settings_load();  // (the shader precompile compiles for the player's settings)

    // what the helper programs get (posix_spawn passes the environment on): their libraries next to them, Python's
    // standard library in the kit, scratch files in the game folder
    char libs[1100] = "";
    if (plat_exe_path(libs, sizeof libs)) {
        char *slash = strrchr(libs, '/');
        if (slash) *slash = 0;
    }
    char home[1100];
    snprintf(home, sizeof home, "%s/python", kit);
    setenv("LD_LIBRARY_PATH", libs, 1);
    setenv("PYTHONHOME", home, 1);
    setenv("PYTHONNOUSERSITE", "1", 1);
    setenv("PYTHONUNBUFFERED", "1", 1);
    unsetenv("PYTHONPATH");
    setenv("TMPDIR", installed ? installed : dir, 1);
    setenv("HOME", installed ? installed : dir, 1);  // (hactool looks for ~/.switch keys there: there are none)
    LOG("[setup] Cerulean setup: game library id %s, kit %s, programs %s, %d jobs\n", gamelib_id(), kit, libs, jobs);
    LOG("[setup] into %s%s%s\n", installed ? installed : dir, installed ? " (rebuilding the game code)" : "",
        package_fd >= 0 ? " from a package" : folder ? " from a folder" : "");
    if ((dir && !rt_allow_game_dir(dir)) || (installed && !rt_allow_game_dir(installed))) {
        LOG("[setup] the game folder %s can't be used\n", installed ? installed : dir);
        free(log), free(data), free(kit), free(dir), free(installed);
        return SETUP_FAIL_COPY;
    }

    SafCtx saf = {env, folder, NULL, NULL};
    FileSource src = {&saf, saf_list, saf_open, NULL};
    if (folder) {
        jclass fc = (*env)->GetObjectClass(env, folder);
        saf.list = (*env)->GetMethodID(env, fc, "list", "(Ljava/lang/String;)[Ljava/lang/String;");
        saf.open = (*env)->GetMethodID(env, fc, "open", "(Ljava/lang/String;)I");
        (*env)->DeleteLocalRef(env, fc);
    }
    SetupJob job = {.folder = folder && saf.list && saf.open ? &src : NULL, .package_fd = package_fd,
                    .keys_fd = keys_fd, .title_keys_fd = title_keys_fd, .installed = installed, .dir = dir,
                    .kit = kit, .jobs = jobs, .shaders = true};
    int result = setup_run(&job);
    if (package_fd >= 0) close(package_fd);
    if (keys_fd >= 0) close(keys_fd);
    if (title_keys_fd >= 0) close(title_keys_fd);
    fflush(stderr);
    free(log), free(data), free(kit), free(dir), free(installed);
    return result;
}

JNIEXPORT jint JNICALL Java_dev_lgpe_port_SetupService_nativeState(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return setup_state();
}

JNIEXPORT jfloat JNICALL Java_dev_lgpe_port_SetupService_nativeProgress(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    return setup_progress();
}

JNIEXPORT void JNICALL Java_dev_lgpe_port_SetupService_nativeCancel(JNIEnv *env, jclass cls) {
    (void)env, (void)cls;
    setup_cancel();
}

JNIEXPORT jstring JNICALL Java_dev_lgpe_port_SetupService_nativeMessage(JNIEnv *env, jclass cls) {
    (void)cls;
    return (*env)->NewStringUTF(env, setup_message());
}

// The game in that exefs folder: "Pikachu", "Eevee" or null.
JNIEXPORT jstring JNICALL Java_dev_lgpe_port_SetupService_nativeGame(JNIEnv *env, jclass cls, jstring jexefs) {
    (void)cls;
    char *exefs = dup_string(env, jexefs);
    const char *name = exefs ? game_name(exefs) : NULL;
    free(exefs);
    return name ? (*env)->NewStringUTF(env, name) : NULL;
}
#endif
