// jni_classes.cpp -- the Java classes the game calls, implemented in C++.
// Each group follows the decompiled Java of the same class (ScorpioJavaUtils, SimpsonsActivity,
// Nimble, ...). Phone-only features (ads, billing, push, Facebook) answer "not available".
#include "jni.h"
#include "video.h"
#include "host.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
static bool g_video_pending;   // displayVideo was called; callbacks go out on the next frame
TextEntry g_text_entry;
bool g_ea_form_opened;
bool g_in_town;
std::atomic<bool> g_quit_requested{false};

typedef std::vector<JV> A;
#define IMPL [](JObject *self, const A &a) -> JV
#define UNUSED (void)self; (void)a

static std::string dotted_to_slash(std::string s) {
    for (auto &c : s) if (c == '.') c = '/';
    return s;
}
static JV str(const std::string &s) { return JV::O(jni_string(s)); }
static std::string arg_str(const A &a, size_t i) { return i < a.size() ? jni_str(a[i].l) : std::string(); }

// ---- preferences (Android SharedPreferences), kept in files/prefs.txt -------------------------
static std::mutex pref_mutex;
static std::map<std::string, std::string> prefs;
static bool prefs_loaded = false;
static std::string prefs_path() { return files_path("prefs.txt"); }
static void prefs_load() {
    if (prefs_loaded) return;
    prefs_loaded = true;
    // binary: a prefs.txt written on Windows (text mode: CRLF) read on Linux kept the CR in each
    // value, and the device id with a CR made the game's server URL invalid ("Cannot Connect")
    std::ifstream f(prefs_path(), std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t t = line.find('\t');
        if (t != std::string::npos) prefs[line.substr(0, t)] = line.substr(t + 1);
    }
}
static void prefs_save() {
    std::ofstream f(prefs_path(), std::ios::binary);
    for (auto &kv : prefs) f << kv.first << '\t' << kv.second << '\n';
}
static std::string pref_get(const std::string &k, const std::string &def) {
    std::lock_guard<std::mutex> lk(pref_mutex);
    prefs_load();
    auto it = prefs.find(k);
    return it == prefs.end() ? def : it->second;
}
static void pref_set(const std::string &k, const std::string &v) {
    std::lock_guard<std::mutex> lk(pref_mutex);
    prefs_load();
    prefs[k] = v;
    prefs_save();
}
static void pref_remove(const std::string &k) {
    std::lock_guard<std::mutex> lk(pref_mutex);
    prefs_load();
    prefs.erase(k);
    prefs_save();
}

// Sound volumes. The game reads play_music/slider_music and play_sfx/slider_sfx in
// ScorpioJNI.init; ScorpioJavaUtils.setAppDefaultLevels writes them (the in-game Options, and
// SimpsonsActivity on first run with the manifest's SliderMusic/SliderSFX). Missing = silent.
static void set_app_default_levels(float music, float sfx) {
    pref_set("play_music", music > 0 ? "1" : "0");
    pref_set("slider_music", std::to_string(music > 0 ? music : 0.f));
    pref_set("play_sfx", sfx > 0 ? "1" : "0");
    pref_set("slider_sfx", std::to_string(sfx > 0 ? sfx : 0.f));
}
void jni_audio_defaults(const std::string &meta) {
    if (pref_get("play_music", "") != "" || pref_get("play_sfx", "") != "") return;   // already set
    float music = 0.5f, sfx = 1.0f;   // the APK's values, if the manifest has none
    size_t i = meta.find("SliderMusic=");
    if (i != std::string::npos) music = (float)atof(meta.c_str() + i + 12);
    i = meta.find("SliderSFX=");
    if (i != std::string::npos) sfx = (float)atof(meta.c_str() + i + 10);
    glog("[pref] first start: music volume %.2f, sound effects %.2f (from the app manifest)\n", music, sfx);
    set_app_default_levels(music, sfx);
}

// a random id made on first run and kept in prefs (stands in for the phone's device id)
static std::string device_id() {
    std::string id = pref_get("pc_device_id", "");
    if (id.empty()) {
        std::random_device rd;
        char b[40];
        snprintf(b, sizeof b, "%08x-%04x-4%03x-a%03x-%08x%04x", rd(), rd() & 0xFFFF, rd() & 0xFFF, rd() & 0xFFF, rd(), rd() & 0xFFFF);
        id = b;
        pref_set("pc_device_id", id);
    }
    return id;
}

static auto t_start = std::chrono::steady_clock::now();
static i64 uptime_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_start).count(); }

// ---- java.lang -------------------------------------------------------------------------------
static void java_lang() {
    static JObject *loader = jni_new("java/lang/ClassLoader");
    JClass *cls = jni_class("java/lang/Class");
    cls->def("getClassLoader", "()Ljava/lang/ClassLoader;", IMPL { UNUSED; return JV::O(loader); }, false);
    cls->def("getName", "()Ljava/lang/String;", IMPL {
        (void)a;
        std::string n = ((JClass *)self)->name;
        for (auto &c : n) if (c == '/') c = '.';
        return str(n);
    }, false);
    jni_class("java/lang/ClassLoader")->def("loadClass", "(Ljava/lang/String;)Ljava/lang/Class;",
        IMPL {
            (void)self;
            if (getenv("TSTO_JNI_LOG")) glog("[jni] loadClass %s\n", arg_str(a, 0).c_str());
            return JV::O(jni_class(dotted_to_slash(arg_str(a, 0))));
        }, false);
    JClass *s = jni_class("java/lang/String");
    s->def("<init>", "([BLjava/lang/String;)V", IMPL {
        JObject *b = J(a[0].l);
        self->is_string = true;
        self->str = b ? std::string((const char *)b->data.data(), b->length) : std::string();
        return JV();
    }, false);
    s->def("getBytes", "(Ljava/lang/String;)[B", IMPL {
        (void)a;
        JObject *b = jni_array('B', self->str.size());
        memcpy(b->data.data(), self->str.data(), self->str.size());
        return JV::O(b);
    }, false);
    s->def("getBytes", "()[B", IMPL {
        (void)a;
        JObject *b = jni_array('B', self->str.size());
        memcpy(b->data.data(), self->str.data(), self->str.size());
        return JV::O(b);
    }, false);
}

// ---- java.util and boxed values ----------------------------------------------------------------
// HashMap / Map / Set / Iterator: entries live in a host vector attached to the object.
struct JMapData { std::vector<std::pair<JV, JV>> e; };
static JMapData &mapdata(JObject *o) {
    if (!o->host) o->host = new JMapData();
    return *(JMapData *)o->host;
}
static bool jv_equal(JV a, JV b) {
    if (a.l == b.l) return true;
    JObject *x = J(a.l), *y = J(b.l);
    if (x && y && x->is_string && y->is_string) return x->str == y->str;
    if (x && y && x->cls == y->cls && x->fields.count("value") && y->fields.count("value")) return x->fields["value"].l == y->fields["value"].l;
    return false;
}
JObject *java_box(const char *cls, JV v) {
    JObject *o = jni_new(cls);
    o->fields["value"] = v;
    return o;
}
JObject *java_hashmap() { return jni_new("java/util/HashMap"); }
void java_map_put(JObject *m, JV k, JV v) {
    auto &d = mapdata(m);
    for (auto &kv : d.e) if (jv_equal(kv.first, k)) { kv.second = v; return; }
    d.e.push_back({k, v});
}
static JObject *make_list(const char *cls, const std::vector<JV> &items) {
    JObject *o = jni_new(cls);
    auto &d = mapdata(o);
    for (auto &v : items) d.e.push_back({v, JV()});
    return o;
}
static void java_util() {
    for (const char *mc : {"java/util/HashMap", "java/util/Map", "java/util/AbstractMap", "java/util/TreeMap"}) {
        JClass *m = jni_class(mc);
        m->def("<init>", "()V", IMPL { UNUSED; return JV(); }, false);
        m->def("<init>", "(I)V", IMPL { UNUSED; return JV(); }, false);
        m->def("put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", IMPL {
            auto &d = mapdata(self);
            for (auto &kv : d.e) if (jv_equal(kv.first, a[0])) { JV old = kv.second; kv.second = a[1]; return old; }
            d.e.push_back({a[0], a[1]});
            return JV();
        }, false);
        m->def("get", "(Ljava/lang/Object;)Ljava/lang/Object;", IMPL {
            for (auto &kv : mapdata(self).e) if (jv_equal(kv.first, a[0])) return kv.second;
            return JV();
        }, false);
        m->def("containsKey", "(Ljava/lang/Object;)Z", IMPL {
            for (auto &kv : mapdata(self).e) if (jv_equal(kv.first, a[0])) return JV::I(1);
            return JV::I(0);
        }, false);
        m->def("remove", "(Ljava/lang/Object;)Ljava/lang/Object;", IMPL {
            auto &e = mapdata(self).e;
            for (size_t i = 0; i < e.size(); i++) if (jv_equal(e[i].first, a[0])) { JV v = e[i].second; e.erase(e.begin() + i); return v; }
            return JV();
        }, false);
        m->def("size", "()I", IMPL { (void)a; return JV::I((i64)mapdata(self).e.size()); }, false);
        m->def("isEmpty", "()Z", IMPL { (void)a; return JV::I(mapdata(self).e.empty()); }, false);
        m->def("entrySet", "()Ljava/util/Set;", IMPL {
            (void)a;
            std::vector<JV> items;
            for (auto &kv : mapdata(self).e) {
                JObject *en = jni_new("java/util/Map$Entry");
                en->fields["key"] = kv.first;
                en->fields["value"] = kv.second;
                items.push_back(JV::O(en));
            }
            return JV::O(make_list("java/util/Set", items));
        }, false);
        m->def("keySet", "()Ljava/util/Set;", IMPL {
            (void)a;
            std::vector<JV> items;
            for (auto &kv : mapdata(self).e) items.push_back(kv.first);
            return JV::O(make_list("java/util/Set", items));
        }, false);
        m->def("values", "()Ljava/util/Collection;", IMPL {
            (void)a;
            std::vector<JV> items;
            for (auto &kv : mapdata(self).e) items.push_back(kv.second);
            return JV::O(make_list("java/util/Collection", items));
        }, false);
    }
    JClass *en = jni_class("java/util/Map$Entry");
    en->def("getKey", "()Ljava/lang/Object;", IMPL { (void)a; return self->fields["key"]; }, false);
    en->def("getValue", "()Ljava/lang/Object;", IMPL { (void)a; return self->fields["value"]; }, false);
    for (const char *sc : {"java/util/Set", "java/util/Collection", "java/util/List", "java/util/ArrayList", "java/util/HashSet"}) {
        JClass *c = jni_class(sc);
        c->def("<init>", "()V", IMPL { UNUSED; return JV(); }, false);
        c->def("size", "()I", IMPL { (void)a; return JV::I((i64)mapdata(self).e.size()); }, false);
        c->def("isEmpty", "()Z", IMPL { (void)a; return JV::I(mapdata(self).e.empty()); }, false);
        c->def("add", "(Ljava/lang/Object;)Z", IMPL { mapdata(self).e.push_back({a[0], JV()}); return JV::I(1); }, false);
        c->def("get", "(I)Ljava/lang/Object;", IMPL {
            auto &e = mapdata(self).e;
            return (size_t)a[0].l < e.size() ? e[(size_t)a[0].l].first : JV();
        }, false);
        c->def("iterator", "()Ljava/util/Iterator;", IMPL {
            (void)a;
            JObject *it = jni_new("java/util/Iterator");
            it->fields["src"] = JV::O(self);
            it->fields["pos"] = JV::I(0);
            return JV::O(it);
        }, false);
        c->def("toArray", "()[Ljava/lang/Object;", IMPL {
            (void)a;
            auto &e = mapdata(self).e;
            JObject *arr = jni_array('L', e.size());
            for (size_t i = 0; i < e.size(); i++) arr->objs[i] = J(e[i].first.l);
            return JV::O(arr);
        }, false);
    }
    JClass *it = jni_class("java/util/Iterator");
    it->def("hasNext", "()Z", IMPL {
        (void)a;
        JObject *src = J(self->fields["src"].l);
        return JV::I(src && (size_t)self->fields["pos"].l < mapdata(src).e.size());
    }, false);
    it->def("next", "()Ljava/lang/Object;", IMPL {
        (void)a;
        JObject *src = J(self->fields["src"].l);
        size_t p = (size_t)self->fields["pos"].l;
        if (!src || p >= mapdata(src).e.size()) return JV();
        self->fields["pos"] = JV::I((i64)p + 1);
        return mapdata(src).e[p].first;
    }, false);

    // boxed numbers: the value lives in field "value"
    struct Box { const char *cls, *valueOf, *getter, *getsig; };
    static const Box boxes[] = {{"java/lang/Long", "(J)Ljava/lang/Long;", "longValue", "()J"},
                                {"java/lang/Integer", "(I)Ljava/lang/Integer;", "intValue", "()I"},
                                {"java/lang/Boolean", "(Z)Ljava/lang/Boolean;", "booleanValue", "()Z"},
                                {"java/lang/Short", "(S)Ljava/lang/Short;", "shortValue", "()S"},
                                {"java/lang/Byte", "(B)Ljava/lang/Byte;", "byteValue", "()B"},
                                {"java/lang/Double", "(D)Ljava/lang/Double;", "doubleValue", "()D"},
                                {"java/lang/Float", "(F)Ljava/lang/Float;", "floatValue", "()F"}};
    for (auto &b : boxes) {
        std::string cls = b.cls;
        JClass *c = jni_class(cls);
        c->def("valueOf", b.valueOf, [cls](JObject *self, const A &a) -> JV { (void)self; return JV::O(java_box(cls.c_str(), a[0])); });
        c->def("<init>", std::string("(") + b.getsig[2] + ")V", IMPL { self->fields["value"] = a[0]; return JV(); }, false);
        c->def(b.getter, b.getsig, IMPL { (void)a; return self->fields["value"]; }, false);
        for (const char *g : {"longValue", "intValue", "doubleValue", "floatValue", "booleanValue"}) {
            std::string sig = std::string("()") + (g[0] == 'l' ? "J" : g[0] == 'i' ? "I" : g[0] == 'd' ? "D" : g[0] == 'f' ? "F" : "Z");
            if (std::string(g) != b.getter) c->def(g, sig, IMPL { (void)a; return self->fields["value"]; }, false);
        }
    }
    JClass *num = jni_class("java/lang/Number");
    for (const char *g : {"longValue", "intValue", "doubleValue", "floatValue"}) {
        std::string sig = std::string("()") + (g[0] == 'l' ? "J" : g[0] == 'i' ? "I" : g[0] == 'd' ? "D" : "F");
        num->def(g, sig, IMPL { (void)a; return self->fields["value"]; }, false);
    }
    jni_class("java/lang/Enum")->def("ordinal", "()I", IMPL { (void)a; return self->fields["ordinal"]; }, false);
    jni_class("java/lang/Enum")->def("name", "()Ljava/lang/String;", IMPL { (void)a; return self->fields["name"]; }, false);
}

// a Java enum constant (ordinal + name), also set as a static field of its class
static JObject *java_enum(const std::string &cls, const char *name, int ordinal) {
    JObject *o = jni_new(cls);
    o->fields["ordinal"] = JV::I(ordinal);
    o->fields["name"] = str(name);
    jni_class(cls)->statics[name] = JV::O(o);
    return o;
}

// ---- com.ea.simpsons ---------------------------------------------------------------------------
static void simpsons() {
    JClass *u = jni_class("com/ea/simpsons/ScorpioJavaUtils");
    u->def("getSharedPreference", "(Ljava/lang/String;)Ljava/lang/String;", IMPL {
        (void)self;
        std::string v = pref_get(arg_str(a, 0), "");
        if (g_trace) glog("[pref] get %s = '%s'\n", arg_str(a, 0).c_str(), v.c_str());
        return str(v);
    });
    u->def("setSharedPreference", "(Ljava/lang/String;Ljava/lang/String;)V", IMPL { (void)self; pref_set(arg_str(a, 0), arg_str(a, 1)); return JV(); });
    u->def("removeSharedPreference", "(Ljava/lang/String;)V", IMPL { (void)self; pref_remove(arg_str(a, 0)); return JV(); });
    u->def("getBooleanPreference", "(Ljava/lang/String;)Z", IMPL { (void)self; return JV::I(pref_get(arg_str(a, 0), "0") == "1"); });
    u->def("setBooleanPreference", "(Ljava/lang/String;Z)V", IMPL { (void)self; pref_set(arg_str(a, 0), a[1].l ? "1" : "0"); return JV(); });
    u->def("getIntPreference", "(Ljava/lang/String;)I", IMPL { (void)self; return JV::I(atoi(pref_get(arg_str(a, 0), "0").c_str())); });
    u->def("setIntPreference", "(Ljava/lang/String;I)V", IMPL { (void)self; pref_set(arg_str(a, 0), std::to_string((i32)a[1].l)); return JV(); });
    u->def("setAppDefaultLevels", "(FF)V", IMPL { (void)self; set_app_default_levels((float)a[0].d, (float)a[1].d); return JV(); });
    u->def("getFloatPreference", "(Ljava/lang/String;)F", IMPL { (void)self; return JV::F(atof(pref_get(arg_str(a, 0), "0").c_str())); });
    u->def("setFloatPreference", "(Ljava/lang/String;F)V", IMPL { (void)self; pref_set(arg_str(a, 0), std::to_string(a[1].d)); return JV(); });
    u->def("setHasLanguageChanged", "(Ljava/lang/String;)Z", IMPL {
        (void)self;
        std::string l = arg_str(a, 0);
        if (pref_get("last_language", "") == l) return JV::I(0);
        pref_set("last_language", l);
        return JV::I(1);
    });
    u->def("CreateNewStringUTFSafe", "([B)Ljava/lang/String;", IMPL {
        (void)self;
        JObject *b = J(a[0].l);
        return str(b ? std::string((const char *)b->data.data(), b->length) : "");
    });
    u->def("getUniqueDeviceID", "()Ljava/lang/String;", IMPL { UNUSED; return str(device_id()); });
    u->def("getUUID", "()Ljava/lang/String;", IMPL { UNUSED; return str(device_id()); });
    u->def("getLanguage", "()Ljava/lang/String;", IMPL { UNUSED; return str("en"); });
    u->def("isOtherMusicPlaying", "()Z", IMPL { UNUSED; return JV::I(0); });
    u->def("enableDisplayThrottle", "()V", IMPL { UNUSED; return JV(); });
    u->def("disableDisplayThrottle", "()V", IMPL { UNUSED; return JV(); });
    u->def("clearPreviousVideo", "()V", IMPL { UNUSED; return JV(); });
    // Videos (video.cpp). If one cannot be played, the game is told at once that it showed and
    // ended (ScorpioJNI.videoVisibleCallback / videoCompleteCallback, sent on the next frame).
    u->def("displayVideo", "(Ljava/lang/String;I)V", IMPL {
        (void)self;
        std::string gp = arg_str(a, 0);
        int flags = a.size() > 1 ? (int)a[1].l : 0;
        std::string hp = host_path(gp.c_str());   // also unpacks a movie from the DLC folder
        std::error_code ec;
        if (!gp.empty() && std::filesystem::exists(std::filesystem::u8path(hp), ec) && video_play(hp, flags)) return JV();
        glog("[video] skipped: %s (flags %d)%s\n", gp.c_str(), flags, gp.empty() ? "" : ": file not found");
        g_video_pending = true;
        return JV();
    });
    u->def("isPlayingVideo", "()Z", IMPL { UNUSED; return JV::I(video_active() ? 1 : 0); });
    u->def("stopVideoIfPlaying", "(Z)V", IMPL { (void)self; (void)a; if (video_active()) video_tap_force(); return JV(); });
    u->def("showDialogNoButton", "(Ljava/lang/String;Ljava/lang/String;)V", IMPL {
        (void)self;
        glog("[game] dialog: %s -- %s\n", arg_str(a, 0).c_str(), arg_str(a, 1).c_str());
        return JV();
    });

    // the game's text boxes: on Android a small dialog with an EditText; here the keyboard
    // types into g_text_entry (main.cpp) and Enter hands the text to ScorpioJNI.setText
    for (const char *cn : {"com/ea/simpsons/ScorpioJNI", "com/ea/simpsons/SimpsonsActivity", "com/bight/android/app/BGActivity"}) {
        jni_class(cn)->def("showKeyboard", "(IIILjava/lang/String;Ljava/lang/String;Ljava/lang/String;II)V", IMPL {
            (void)self;
            glog("[text] showKeyboard(%d, %d, %d, '%s', '%s', '%s', %d, %d)\n", (int)a[0].l, (int)a[1].l, (int)a[2].l,
                 arg_str(a, 3).c_str(), arg_str(a, 4).c_str(), arg_str(a, 5).c_str(), (int)a[6].l, (int)a[7].l);
            g_text_entry.text = g_text_entry.original = arg_str(a, 3);
            g_text_entry.active = true;
            return JV();
        });
        jni_class(cn)->def("hideKeyboard", "(Z)V", IMPL { UNUSED; g_text_entry.active = false; return JV(); });
        jni_class(cn)->def("setTextEntryFilter", "(II)V", IMPL { UNUSED; return JV(); });
    }

    JClass *act = jni_class("com/ea/simpsons/SimpsonsActivity");
    act->def("getAvailableMemory", "()J", IMPL { UNUSED; return JV::I(4ll << 30); });
    // the game's "quit": on Android it sends the app to the background (moveTaskToBack); on the
    // PC the main loop then pauses the game (it saves) and closes
    act->def("pressBackButton", "()V", IMPL { UNUSED; glog("[jni] pressBackButton: the game wants to quit\n"); g_quit_requested = true; return JV(); });
    act->def("getFreeMemory", "()J", IMPL { UNUSED; return JV::I(2ll << 30); });
    act->def("getFreeDiskSpace", "()J", IMPL { UNUSED; return JV::I(64ll << 30); });
    act->def("isThreadComplete", "()Z", IMPL { UNUSED; return JV::I(1); });
    act->def("hasConnectivity", "()Z", IMPL { UNUSED; return JV::I(getenv("TSTO_OFFLINE") ? 0 : 1); });
    act->def("isAirplaneMode", "()Z", IMPL { UNUSED; return JV::I(0); });
    act->def("wasCreatedViaLocalNotification", "()Z", IMPL { UNUSED; return JV::I(0); });
    act->def("wasResumedViaLocalNotification", "()Z", IMPL { UNUSED; return JV::I(0); });
    act->def("isFirstRun", "()Z", IMPL { UNUSED; return JV::I(pref_get("pc_first_run_done", "0") == "1" ? 0 : 1); });

    JClass *sj = jni_class("com/ea/simpsons/ScorpioJNI");
    sj->def("GetUptime", "()I", IMPL { UNUSED; return JV::I((i32)uptime_ms()); });
    sj->def("SetSleepEnabled", "(Z)V", IMPL { UNUSED; return JV(); });
    sj->def("getCurrentEADeviceId", "()Ljava/lang/String;", IMPL { UNUSED; return str(device_id()); });
    sj->def("getHorizontalMargin", "()I", IMPL { UNUSED; return JV::I(0); });
    sj->def("setNimbleTrackingEnabled", "(Z)V", IMPL { UNUSED; return JV(); });
    sj->def("sendSynergyTelemetryEvent", "(IILjava/lang/String;ILjava/lang/String;ILjava/lang/String;Ljava/lang/String;)V", IMPL { UNUSED; return JV(); });

    JClass *ns = jni_class("com/ea/simpsons/NetworkStatus");
    ns->def("getConnectionType", "()Ljava/lang/String;", IMPL { UNUSED; return str("WIFI"); });
    ns->def("UsingMobileData", "()Z", IMPL { UNUSED; return JV::I(0); });

    JClass *ac = jni_class("com/ea/simpsons/AppCenterJava");
    ac->def("Log", "(Ljava/lang/String;)V", IMPL {
        (void)self;
        std::string m = arg_str(a, 0);
        glog("[appcenter] %s\n", m.c_str());
        // the EA account form (eMenu_TNTLogInOrSignUp) cannot work offline: main.cpp closes it
        if (m.find("Show Menu - ID:63 (") != std::string::npos && !getenv("TSTO_EA_FORM")) g_ea_form_opened = true;
        // the top-level state (from <MainState>): LoadingState, FrontEndState (title) or GameState (town)
        size_t ls = m.find("Load State <");
        if (ls != std::string::npos && m.find("> from <MainState>") != std::string::npos)
            g_in_town = m.compare(ls + 12, 10, "GameState>") == 0;
        return JV();
    });
    ac->def("SetKey", "(Ljava/lang/String;Ljava/lang/String;)V", IMPL { UNUSED; return JV(); });
}

// ---- com.bight.android.jni ----------------------------------------------------------------------
static void bight() {
    JClass *ji = jni_class("com/bight/android/jni/JNIInterface");
    ji->def("<init>", "()V", IMPL { UNUSED; return JV(); }, false);
    ji->def("mkdir", "(Ljava/lang/String;)Z", IMPL {
        (void)self;
        std::error_code ec;
        std::filesystem::create_directories(host_path(arg_str(a, 0).c_str()), ec);
        return JV::I(ec ? 0 : 1);
    });
    // recursive delete (ScorpioJavaUtils.DeleteRecursive); only inside the game's own folder
    ji->def("rmdir", "(Ljava/lang/String;)Z", IMPL {
        (void)self;
        std::string gp = arg_str(a, 0);
        while (gp.size() > 6 && gp.back() == '/') gp.pop_back();
        if (gp.rfind("/tsto/", 0) != 0 || gp.size() <= 6 || gp.find("..") != std::string::npos) {
            glog("[jni] rmdir refused: %s\n", gp.c_str());
            return JV::I(0);
        }
        std::error_code ec;
        std::filesystem::remove_all(host_path(gp.c_str()), ec);
        if (g_trace) glog("[jni] rmdir %s\n", gp.c_str());
        return JV::I(ec ? 0 : 1);
    });
}

static std::vector<JObject *> nimble_components;
void nimble_components_launch() {
    static const char *CC = "com/ea/nimble/bridge/NimbleCppComponentRegistrar$NimbleCppComponent";
    for (const char *step : {"setup", "restore"})
        for (JObject *c : nimble_components) jni_call_native_obj(CC, step, c);
    if (jni_has_native("com/ea/nimble/bridge/NimbleCppApplicationLifeCycle", "onApplicationLaunch"))
        jni_call_native_obj("com/ea/nimble/bridge/NimbleCppApplicationLifeCycle", "onApplicationLaunch",
                            jni_new("com/ea/nimble/bridge/NimbleCppApplicationLifeCycle"), {gptr(jni_new("android/content/Intent"))});
    for (JObject *c : nimble_components) jni_call_native_obj(CC, "resume", c);
    glog("[nimble] %zu C++ components started\n", nimble_components.size());
}

// ---- com.ea.nimble -----------------------------------------------------------------------------
static void nimble() {
    // C++ components register themselves; Nimble's Base then runs setup/restore/resume on each
    JClass *reg = jni_class("com/ea/nimble/bridge/NimbleCppComponentRegistrar");
    reg->def("register", "(Ljava/lang/String;)V", IMPL {
        (void)self;
        JObject *c = jni_new("com/ea/nimble/bridge/NimbleCppComponentRegistrar$NimbleCppComponent");
        c->fields["m_componentId"] = a[0];
        nimble_components.push_back(c);
        glog("[nimble] component registered: %s\n", arg_str(a, 0).c_str());
        return JV();
    });
    reg->def("getComponentId", "(Lcom/ea/nimble/Component;)Ljava/lang/String;", IMPL {
        (void)self;
        JObject *c = J(a[0].l);
        return c ? c->fields["m_componentId"] : JV();
    });
    jni_class("com/ea/nimble/bridge/NimbleCppComponentRegistrar$NimbleCppComponent")->def("getComponentId", "()Ljava/lang/String;",
        IMPL { (void)a; return self->fields["m_componentId"]; }, false);

    static JObject *ilog = jni_new("com/ea/nimble/ILog");
    jni_class("com/ea/nimble/Log")->def("getComponent", "()Lcom/ea/nimble/ILog;", IMPL { UNUSED; return JV::O(ilog); });
    JClass *il = jni_class("com/ea/nimble/ILog");
    il->def("getThresholdLevel", "()I", IMPL { UNUSED; return JV::I(getenv("TSTO_NIMBLE_VERBOSE") ? 100 : 400); }, false);   // warnings and up
    il->def("writeWithTitle", "(ILjava/lang/String;Ljava/lang/String;[Ljava/lang/Object;)V", IMPL {
        (void)self;
        glog("[nimble %d] %s: %s\n", (int)a[0].l, arg_str(a, 1).c_str(), arg_str(a, 2).c_str());
        return JV();
    }, false);

    // Persistence: a key/value store per component; values are kept in memory for now
    JClass *st = jni_class("com/ea/nimble/Persistence$Storage");
    for (const char *n : {"DOCUMENT", "CACHE", "TEMP"}) {
        JObject *o = jni_new("com/ea/nimble/Persistence$Storage");
        o->fields["name"] = str(n);
        st->statics[n] = JV::O(o);
    }
    jni_class("com/ea/nimble/PersistenceService")->def("getPersistenceForNimbleComponent",
        "(Ljava/lang/String;Lcom/ea/nimble/Persistence$Storage;)Lcom/ea/nimble/Persistence;", IMPL {
            (void)self;
            static std::map<std::string, JObject *> stores;
            std::string k = arg_str(a, 0);
            JObject *&p = stores[k];
            if (!p) { p = jni_new("com/ea/nimble/Persistence"); p->fields["component"] = str(k); }
            return JV::O(p);
        });
    JClass *pc = jni_class("com/ea/nimble/Persistence");
    pc->def("setValue", "(Ljava/lang/String;Ljava/io/Serializable;)V", IMPL { self->fields["v:" + arg_str(a, 0)] = a[1]; return JV(); }, false);
    pc->def("getStringValue", "(Ljava/lang/String;)Ljava/lang/String;", IMPL {
        auto it = self->fields.find("v:" + arg_str(a, 0));
        return it == self->fields.end() ? JV() : it->second;
    }, false);
    pc->def("getValue", "(Ljava/lang/String;)Ljava/io/Serializable;", IMPL {
        auto it = self->fields.find("v:" + arg_str(a, 0));
        return it == self->fields.end() ? JV() : it->second;
    }, false);
    pc->def("synchronize", "()V", IMPL { UNUSED; return JV(); }, false);
}

// ---- Nimble's Java services that its C++ side asks for ------------------------------------------
// Synergy "director" data: the server addresses Nimble uses. All point at the in-process server.
static std::string synergy_url(const std::string &key) {
    if (key == "nexus.connect") return "http://accounts.tsto.local/";
    if (key == "nexus.proxy") return "http://gateway.tsto.local/";
    if (key == "nexus.portal") return "http://signin.tsto.local/";
    if (key == "synergy.director") return "http://director.tsto.local";
    std::string host = key;
    for (auto &c : host) if (c == '.') c = '-';
    return "http://" + host + ".tsto.local";
}
static std::string synergy_id() {
    std::string id = pref_get("pc_synergy_id", "");
    if (id.empty()) {
        std::random_device rd;
        id = std::to_string(1000000000ull + rd() % 900000000ull);
        pref_set("pc_synergy_id", id);
    }
    return id;
}
static std::map<std::string, std::vector<JObject *>> receivers;   // Utility.registerReceiver

// callbacks into Nimble's C++ side (BaseNativeCallback.nativeCallback). Android runs them on a
// worker thread, later; here they wait in a queue the main loop empties every frame.
struct PendingCallback { i64 id; std::vector<JObject *> args; };
static std::mutex cb_mutex;
static std::vector<PendingCallback> cb_queue;
static void native_callback_later(i64 id, std::vector<JObject *> args) {
    std::lock_guard<std::mutex> lk(cb_mutex);
    cb_queue.push_back({id, std::move(args)});
}
static void video_pump() {
    if (!g_video_pending) return;
    g_video_pending = false;
    jni_call_native("com/ea/simpsons/ScorpioJNI", "videoVisibleCallback", {});
    jni_call_native("com/ea/simpsons/ScorpioJNI", "videoCompleteCallback", {1});
}
void nimble_pump() {
    video_pump();
    std::vector<PendingCallback> q;
    { std::lock_guard<std::mutex> lk(cb_mutex); q.swap(cb_queue); }
    for (auto &c : q) {
        JObject *arr = jni_array('L', c.args.size());
        for (size_t i = 0; i < c.args.size(); i++) arr->objs[i] = c.args[i];
        jni_call_native("com/ea/nimble/bridge/BaseNativeCallback", "nativeCallback", {(u64)c.id, gptr(arr)});
    }
}
// Utility.sendBroadcast*: every receiver of that name gets (action, map of extras)
static void broadcast(const std::string &name, JObject *extras) {
    auto it = receivers.find(name);
    if (getenv("TSTO_JNI_LOG")) glog("[nimble] broadcast %s -> %zu receivers\n", name.c_str(), it == receivers.end() ? 0 : it->second.size());
    if (it == receivers.end()) return;
    for (JObject *r : it->second) native_callback_later(r->fields["m_id"].l, {jni_string(name), extras ? extras : java_hashmap()});
}

static void nimble_services() {
    static JObject *synergy_env = jni_new("com/ea/nimble/SynergyEnvironmentImpl");
    static JObject *app_env = jni_new("com/ea/nimble/ApplicationEnvironmentImpl");
    jni_class("com/ea/nimble/SynergyEnvironment")->def("getComponent", "()Lcom/ea/nimble/ISynergyEnvironment;", IMPL { UNUSED; return JV::O(synergy_env); });
    jni_class("com/ea/nimble/ApplicationEnvironment")->def("getComponent", "()Lcom/ea/nimble/IApplicationEnvironment;", IMPL { UNUSED; return JV::O(app_env); });

    JClass *se = jni_class("com/ea/nimble/ISynergyEnvironment");
    se->def("isDataAvailable", "()Z", IMPL { UNUSED; return JV::I(1); }, false);
    se->def("isUpdateInProgress", "()Z", IMPL { UNUSED; return JV::I(0); }, false);
    se->def("isFeatureDisabled", "(Ljava/lang/String;)Z", IMPL { UNUSED; return JV::I(0); }, false);
    se->def("checkAndInitiateSynergyEnvironmentUpdate", "()Lcom/ea/nimble/Error;", IMPL { UNUSED; return JV(); }, false);
    se->def("getServerUrlWithKey", "(Ljava/lang/String;)Ljava/lang/String;", IMPL { (void)self; return str(synergy_url(arg_str(a, 0))); }, false);
    se->def("getSynergyDirectorServerUrl", "(Lcom/ea/nimble/NimbleConfiguration;)Ljava/lang/String;", IMPL { UNUSED; return str(synergy_url("synergy.director")); }, false);
    se->def("getEADeviceId", "()Ljava/lang/String;", IMPL { UNUSED; return str(device_id()); }, false);
    se->def("getEAHardwareId", "()Ljava/lang/String;", IMPL { UNUSED; return str("2363"); }, false);
    se->def("getSynergyId", "()Ljava/lang/String;", IMPL { UNUSED; return str(synergy_id()); }, false);
    se->def("getSellId", "()Ljava/lang/String;", IMPL { UNUSED; return str("857119"); }, false);
    se->def("getProductId", "()Ljava/lang/String;", IMPL { UNUSED; return str("48302"); }, false);
    se->def("getGosMdmAppKey", "()Ljava/lang/String;", IMPL { UNUSED; return str("simpsons-4-platform"); }, false);
    se->def("getNexusClientId", "()Ljava/lang/String;", IMPL { UNUSED; return str("simpsons4-android-client"); }, false);
    se->def("getNexusClientSecret", "()Ljava/lang/String;", IMPL { UNUSED; return str("pc-local"); }, false);
    se->def("getTrackingPostInterval", "()I", IMPL { UNUSED; return JV::I(300); }, false);
    se->def("getLatestAppVersionCheckResult", "()I", IMPL { UNUSED; return JV::I(0); }, false);

    JClass *ae = jni_class("com/ea/nimble/IApplicationEnvironment");
    struct { const char *name, *value; } app_strings[] = {
        {"getApplicationLanguageCode", "en"}, {"getShortApplicationLanguageCode", "en"},
        {"getApplicationName", "The Simpsons: Tapped Out"}, {"getApplicationVersion", "4.69.5"},
        {"getApplicationBundleId", "com.ea.game.simpsons4_row"}, {"getCarrier", ""}, {"getCurrencyCode", "USD"},
        {"getDeviceBrand", "PC"}, {"getDeviceCodename", "pc"}, {"getDeviceFingerprint", "pc"},
        {"getDeviceManufacturer", "PC"}, {"getDeviceModel", "PC"}, {"getDeviceString", "PC"}, {"getOsVersion", "13"},
        {"getDocumentPath", "/tsto/files/nimble/doc"}, {"getCachePath", "/tsto/cache/nimble"}, {"getTempPath", "/tsto/cache/tmp"},
        {"getAdvertisingId", ""}, {"getGoogleAdvertisingId", ""}, {"getGameSpecifiedPlayerId", ""}};
    for (auto &st : app_strings) {
        std::string v = st.value;
        ae->def(st.name, "()Ljava/lang/String;", [v](JObject *self, const A &a) -> JV { UNUSED; return str(v); }, false);
    }
    ae->def("getAndroidId", "()Ljava/lang/String;", IMPL { UNUSED; return str(device_id()); }, false);
    ae->def("getAgeCompliance", "()I", IMPL { UNUSED; return JV::I(1); }, false);
    for (const char *n : {"isAppCracked", "isDeviceRooted", "isLimitAdTrackingEnabled", "getIadAttribution"})
        ae->def(n, "()Z", IMPL { UNUSED; return JV::I(0); }, false);
    ae->def("getParameter", "(Ljava/lang/String;)Ljava/lang/String;", IMPL { UNUSED; return JV(); }, false);
    ae->def("refreshAgeCompliance", "()V", IMPL { UNUSED; return JV(); }, false);
    ae->def("setApplicationLanguageCode", "(Ljava/lang/String;)V", IMPL { UNUSED; return JV(); }, false);
    ae->def("setGameSpecifiedPlayerId", "(Ljava/lang/String;)V", IMPL { UNUSED; return JV(); }, false);
    ae->def("setPlayerId", "(Ljava/lang/String;Ljava/lang/String;)V", IMPL { UNUSED; return JV(); }, false);

    // app configuration (the phone's nimble config file): nothing set
    JClass *ac = jni_class("com/ea/nimble/NimbleApplicationConfiguration");
    ac->def("configValueExists", "(Ljava/lang/String;)Z", IMPL { UNUSED; return JV::I(0); });
    ac->def("getConfigValueAsString", "(Ljava/lang/String;)Ljava/lang/String;", IMPL { UNUSED; return JV(); });

    // callbacks into C++: BaseNativeCallback(id); broadcast receivers by notification name
    jni_class("com/ea/nimble/bridge/BaseNativeCallback")->def("<init>", "(I)V", IMPL { self->fields["m_id"] = a[0]; return JV(); }, false);
    JClass *ut = jni_class("com/ea/nimble/Utility");
    ut->def("registerReceiver", "(Ljava/lang/String;Landroid/content/BroadcastReceiver;)V", IMPL {
        (void)self;
        receivers[arg_str(a, 0)].push_back(J(a[1].l));
        if (getenv("TSTO_JNI_LOG")) glog("[nimble] receiver for %s\n", arg_str(a, 0).c_str());
        return JV();
    });
    ut->def("unregisterReceiver", "(Landroid/content/BroadcastReceiver;)V", IMPL {
        (void)self;
        for (auto &kv : receivers) std::erase(kv.second, J(a[0].l));
        return JV();
    });
    ut->def("sendBroadcast", "(Ljava/lang/String;)V", IMPL { (void)self; broadcast(arg_str(a, 0), nullptr); return JV(); });
    ut->def("sendBroadcast", "(Ljava/lang/String;Ljava/util/Map;)V", IMPL { (void)self; broadcast(arg_str(a, 0), J(a[1].l)); return JV(); });
    ut->def("sendBroadcastSerializable", "(Ljava/lang/String;Ljava/util/Map;)V", IMPL { (void)self; broadcast(arg_str(a, 0), J(a[1].l)); return JV(); });
    ut->def("readFile", "(Ljava/lang/String;)Ljava/lang/String;", IMPL {
        (void)self;   // an asset of the APK (copied into files/ like the others)
        std::ifstream f(files_path(arg_str(a, 0)), std::ios::binary);
        if (!f) return JV();
        std::string d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        return str(d);
    });

    // network status: always online (the "network" is the in-process server)
    static JObject *net = jni_new("com/ea/nimble/NetworkImpl");
    java_enum("com/ea/nimble/Network$Status", "UNKNOWN", 0);
    java_enum("com/ea/nimble/Network$Status", "NONE", 1);
    java_enum("com/ea/nimble/Network$Status", "DEAD", 2);
    static JObject *net_ok = java_enum("com/ea/nimble/Network$Status", "OK", 3);
    JClass *nc = jni_class("com/ea/nimble/Network");
    nc->def("getComponent", "()Lcom/ea/nimble/INetwork;", IMPL { UNUSED; return JV::O(net); });
    nc->def("getHttpProxy", "()Ljava/lang/String;", IMPL { UNUSED; return JV(); });
    JClass *inet = jni_class("com/ea/nimble/INetwork");
    inet->def("getStatus", "()Lcom/ea/nimble/Network$Status;", IMPL { UNUSED; return JV::O(net_ok); }, false);
    inet->def("isNetworkWifi", "()Z", IMPL { UNUSED; return JV::I(1); }, false);
    inet->def("forceRedetectNetworkStatus", "()V", IMPL { UNUSED; return JV(); }, false);

    static JObject *idm = jni_new("com/ea/nimble/SynergyIdManagerImpl");
    jni_class("com/ea/nimble/SynergyIdManager")->def("getComponent", "()Lcom/ea/nimble/ISynergyIdManager;", IMPL { UNUSED; return JV::O(idm); });
    JClass *isid = jni_class("com/ea/nimble/ISynergyIdManager");
    isid->def("getSynergyId", "()Ljava/lang/String;", IMPL { UNUSED; return str(synergy_id()); }, false);
    isid->def("getAnonymousSynergyId", "()Ljava/lang/String;", IMPL { UNUSED; return str(synergy_id()); }, false);
    // Google SafetyNet check before the anonymous login: answered with a placeholder token (the
    // in-process server does not check it)
    ae->def("requestSafetyNetAttestation", "([BLcom/ea/nimble/IApplicationEnvironment$SafetyNetAttestationCallback;)V", IMPL {
        (void)self;
        JObject *cb = J(a[1].l);
        if (cb) native_callback_later(cb->fields["m_id"].l, {jni_string("pc-local-attestation"), nullptr});
        return JV();
    }, false);
    ae->def("getPlayerIdMap", "()Ljava/util/Map;", IMPL { UNUSED; return JV::O(java_hashmap()); }, false);

    // com.ea.nimble.Error(domain, code, message, cause)
    JClass *er = jni_class("com/ea/nimble/Error");
    er->def("<init>", "(Ljava/lang/String;ILjava/lang/String;Ljava/lang/Throwable;)V", IMPL {
        self->fields["domain"] = a[0]; self->fields["code"] = a[1]; self->fields["message"] = a[2];
        return JV();
    }, false);
    er->def("getCode", "()I", IMPL { (void)a; return self->fields["code"]; }, false);
    er->def("getDomain", "()Ljava/lang/String;", IMPL { (void)a; return self->fields["domain"]; }, false);
    er->def("getMessage", "()Ljava/lang/String;", IMPL { (void)a; return self->fields["message"]; }, false);

    JClass *pc = jni_class("com/ea/nimble/Persistence");
    pc->def("setEncryption", "(Z)V", IMPL { UNUSED; return JV(); }, false);
    pc->def("setBackUp", "(Z)V", IMPL { UNUSED; return JV(); }, false);

    // ScorpioJNI's Synergy helpers (Java wrappers around the services above)
    JClass *sj = jni_class("com/ea/simpsons/ScorpioJNI");
    sj->def("getIsNimbleSynergyDataAvailable", "()Z", IMPL { UNUSED; return JV::I(1); });
    sj->def("getCurrentSynergyId", "()Ljava/lang/String;", IMPL { UNUSED; return str(synergy_id()); });
    sj->def("getCurrentAdvertisingId", "()Ljava/lang/String;", IMPL { UNUSED; return str(""); });
    sj->def("getOverrideSynergyId", "()Ljava/lang/String;", IMPL { UNUSED; return str(""); });
    sj->def("updateNimbleSynergyUIDOverride", "(Ljava/lang/String;)V", IMPL { UNUSED; return JV(); });
    jni_class("com/ea/simpsons/AppCenterJava")->def("SetUserID", "(Ljava/lang/String;)V", IMPL { UNUSED; return JV(); });
    jni_class("com/ea/simpsons/facebook/AndroidFacebookManager")->def("iIsTokenValid", "()Z", IMPL { UNUSED; return JV::I(0); });
    // Nimble tracking (telemetry): a component that accepts and drops everything
    static JObject *tracking = jni_new("com/ea/nimble/tracking/TrackingImpl");
    jni_class("com/ea/nimble/tracking/Tracking")->def("getComponent", "()Lcom/ea/nimble/tracking/ITracking;", IMPL { UNUSED; return JV::O(tracking); });
    JClass *itr = jni_class("com/ea/nimble/tracking/ITracking");
    itr->def("getEnable", "()Z", IMPL { UNUSED; return JV::I(0); }, false);
    itr->def("isEnabled", "()Z", IMPL { UNUSED; return JV::I(0); }, false);
    pc->def("hasKey", "(Ljava/lang/String;)Z", IMPL { return JV::I(self->fields.count("v:" + arg_str(a, 0)) ? 1 : 0); }, false);
}

void register_java_classes() {
    java_util();
    nimble_services();
    java_lang();
    simpsons();
    bight();
    nimble();
}
