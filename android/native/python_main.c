// The Python interpreter for the on-device setup (liblgpe-python.so: Android runs programs only from the APK's native
// library folder, under lib*.so names). The official CPython Android package is a library for embedding; this is its
// command line, which the setup (runtime/gamebuild.c) runs the generator with: `liblgpe-python.so gen.py ...`.
//
// The standard library is the setup kit's (tools/android_kit.py), found through PYTHONHOME (set by the setup,
// runtime/platform/android_setup.c), and libpython3.15.so next to this program through LD_LIBRARY_PATH. Started as a
// program, sys.executable is set, so CPython's Android support leaves stdout and stderr alone (it sends them to logcat
// only when embedded): the generator's progress lines reach its log file, which the setup reads.
#include <Python.h>

int main(int argc, char **argv) { return Py_BytesMain(argc, argv); }
