// jni.h -- a small Java world for the game's native code: classes, objects, strings, arrays,
// and a JNIEnv/JavaVM whose function tables point at host functions.
//
// Java methods the game calls are implemented in C++ (jni_classes.cpp). A method nobody
// implemented logs its name once and returns 0/null, so new needs show up in the log.
#pragma once
#include "cpu.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

struct JClass;
struct JObject;

struct JV {             // one Java value
    u64 l = 0;          // int, long, boolean, char, object handle
    double d = 0;       // float, double
    static JV I(i64 v) { JV j; j.l = (u64)v; return j; }
    static JV O(JObject *o) { JV j; j.l = gptr(o); return j; }
    static JV F(double v) { JV j; j.d = v; return j; }
};

typedef std::function<JV(JObject *self, const std::vector<JV> &args)> JImpl;

struct JMethod {
    JClass *cls;
    std::string name, sig;
    bool is_static;
    JImpl impl;          // host implementation
    u64 native_fn = 0;   // guest function (RegisterNatives / Java_* export)
    bool warned = false;
};

struct JField {
    JClass *cls;
    std::string name, sig;
    bool is_static;
};

struct JObject {
    JClass *cls = nullptr;
    std::map<std::string, JV> fields;
    // string
    bool is_string = false;
    std::string str;                 // UTF-8
    // arrays: elem = 'Z','B','C','S','I','J','F','D' or 'L' (objects)
    char elem = 0;
    std::vector<u8> data;            // primitive elements
    std::vector<JObject *> objs;     // object elements
    size_t length = 0;
    void *host = nullptr;            // host payload for special classes
    virtual ~JObject() {}
};

struct JClass : JObject {
    std::string name;                // "com/ea/simpsons/ScorpioJNI"
    JClass *super = nullptr;
    std::map<std::string, JMethod *> methods;   // name + sig
    std::map<std::string, JField *> jfields;
    std::map<std::string, JV> statics;
    JMethod *method(const std::string &name, const std::string &sig, bool is_static);
    void def(const std::string &name, const std::string &sig, JImpl impl, bool is_static = true);
};

JClass *jni_class(const std::string &name);       // find or create
JObject *jni_new(const std::string &cls);
JObject *jni_string(const std::string &utf8);
std::string jni_str(u64 handle);                  // jstring -> UTF-8
JObject *jni_array(char elem, size_t n);
JObject *J(u64 handle);

void jni_init();
u64 jni_env();     // JNIEnv* for the game
u64 jni_vm();      // JavaVM*

// Call a native method of the game: looks up RegisterNatives first, then the Java_* export.
// Arguments: integer/object ones in `args`, floats in `fargs` (in AAPCS order the two lists are
// separate, so this matches the C calling convention).
u64 jni_call_native(const char *cls, const char *name, std::vector<u64> args, std::vector<u64> vbits = {});
// an instance native method: `self` is passed as the jobject
u64 jni_call_native_obj(const char *cls, const char *name, JObject *self, std::vector<u64> args = {}, std::vector<u64> vbits = {});
// Nimble: the C++ components registered through NimbleCppComponentRegistrar.register()
void nimble_components_launch();   // setup + restore + onApplicationLaunch + resume
void nimble_pump();                // deliver queued Java -> C++ callbacks (call every frame)
JObject *java_hashmap();
void java_map_put(JObject *m, JV k, JV v);
JObject *java_box(const char *cls, JV v);
bool jni_has_native(const char *cls, const char *name);

void register_java_classes();   // jni_classes.cpp

// the game's on-screen text box (BGActivity.showKeyboard), typed into from main.cpp
struct TextEntry { bool active = false; std::string text, original; };
extern TextEntry g_text_entry;
extern bool g_ea_form_opened;   // the game opened its EA login form (see main.cpp)
#include <atomic>
extern std::atomic<bool> g_quit_requested;   // the game asked to quit (pressBackButton)
extern bool g_in_town;
void jni_audio_defaults(const std::string &meta);   // write the start-up volumes if never set          // the game is in its town (GameState), not the title or loading
