// jni.cpp -- JNIEnv / JavaVM for the game. See jni.h.
#include "jni.h"

#include "host.h"

#include <cstdio>
#include <mutex>

static std::recursive_mutex jmutex;
static std::map<std::string, JClass *> classes;

JObject *J(u64 h) { return (JObject *)(uintptr_t)h; }

JClass *jni_class(const std::string &name) {
    std::lock_guard<std::recursive_mutex> lk(jmutex);
    auto it = classes.find(name);
    if (it != classes.end()) return it->second;
    JClass *c = new JClass;
    c->name = name;
    classes[name] = c;
    c->cls = (name == "java/lang/Class") ? c : jni_class("java/lang/Class");
    if (name != "java/lang/Object") c->super = jni_class("java/lang/Object");
    return c;
}

JMethod *JClass::method(const std::string &n, const std::string &s, bool st) {
    std::lock_guard<std::recursive_mutex> lk(jmutex);
    std::string key = n + s;
    for (JClass *c = this; c; c = c->super) {
        auto it = c->methods.find(key);
        if (it != c->methods.end()) return it->second;
    }
    JMethod *m = new JMethod{this, n, s, st, nullptr};
    methods[key] = m;
    return m;
}
void JClass::def(const std::string &n, const std::string &s, JImpl impl, bool st) {
    JMethod *m = method(n, s, st);
    m->impl = impl;
    m->is_static = st;
}

JObject *jni_new(const std::string &cls) { JObject *o = new JObject; o->cls = jni_class(cls); return o; }
JObject *jni_string(const std::string &s) { JObject *o = new JObject; o->cls = jni_class("java/lang/String"); o->is_string = true; o->str = s; return o; }
std::string jni_str(u64 h) { JObject *o = J(h); return (o && o->is_string) ? o->str : std::string(); }
static size_t elem_size(char e) { switch (e) { case 'Z': case 'B': return 1; case 'C': case 'S': return 2; case 'J': case 'D': return 8; default: return 4; } }
JObject *jni_array(char elem, size_t n) {
    JObject *o = new JObject;
    o->cls = jni_class(std::string("[") + elem);
    o->elem = elem;
    o->length = n;
    if (elem == 'L') o->objs.assign(n, nullptr);
    else o->data.assign(n * elem_size(elem), 0);
    return o;
}

// UTF-8 <-> UTF-16 for GetStringChars and friends
static std::u16string to16(const std::string &s) {
    std::u16string o;
    for (size_t i = 0; i < s.size();) {
        u32 c = (u8)s[i];
        int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        if (n == 2) c &= 0x1F; else if (n == 3) c &= 0x0F; else if (n == 4) c &= 0x07;
        for (int k = 1; k < n && i + k < s.size(); k++) c = (c << 6) | (s[i + k] & 0x3F);
        i += n;
        if (c >= 0x10000) { c -= 0x10000; o += (char16_t)(0xD800 + (c >> 10)); o += (char16_t)(0xDC00 + (c & 0x3FF)); }
        else o += (char16_t)c;
    }
    return o;
}
static std::string from16(const u16 *p, size_t n) {
    std::string o;
    for (size_t i = 0; i < n; i++) {
        u32 c = p[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) { c = 0x10000 + ((c - 0xD800) << 10) + (p[i + 1] - 0xDC00); i++; }
        if (c < 0x80) o += (char)c;
        else if (c < 0x800) { o += (char)(0xC0 | (c >> 6)); o += (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { o += (char)(0xE0 | (c >> 12)); o += (char)(0x80 | ((c >> 6) & 63)); o += (char)(0x80 | (c & 63)); }
        else { o += (char)(0xF0 | (c >> 18)); o += (char)(0x80 | ((c >> 12) & 63)); o += (char)(0x80 | ((c >> 6) & 63)); o += (char)(0x80 | (c & 63)); }
    }
    return o;
}

// ---- signatures -------------------------------------------------------------------------------
static void parse_sig(const std::string &sig, std::vector<char> &args, char &ret) {
    size_t i = 1;
    while (i < sig.size() && sig[i] != ')') {
        char c = sig[i];
        if (c == '[') {
            while (sig[i] == '[') i++;
            if (sig[i] == 'L') i = sig.find(';', i);
            i++;
            args.push_back('L');
            continue;
        }
        if (c == 'L') { i = sig.find(';', i) + 1; args.push_back('L'); continue; }
        args.push_back(c);
        i++;
    }
    ret = i + 1 < sig.size() ? sig[i + 1] : 'V';
    if (ret == '[') ret = 'L';
}

static JV trunc_int(char t, u64 v) {
    switch (t) {
    case 'Z': return JV::I(v & 0xFF ? 1 : 0);
    case 'B': return JV::I((i8)v);
    case 'C': return JV::I((u16)v);
    case 'S': return JV::I((i16)v);
    case 'I': return JV::I((i32)v);
    default: return JV::I((i64)v);
    }
}

// mode 0 = variadic registers (start after `named` integer registers), 1 = va_list, 2 = jvalue*
static std::vector<JV> read_args(Ctx &c, const std::string &sig, int mode, int named, u64 src) {
    std::vector<char> types;
    char ret;
    parse_sig(sig, types, ret);
    std::vector<JV> out;
    if (mode == 0) {
        ArgReader r(c, named, 0);
        for (char t : types) {
            if (t == 'F' || t == 'D') out.push_back(JV::F(r.next_double()));
            else out.push_back(trunc_int(t, r.next_int()));
        }
    } else if (mode == 1) {
        VaListReader r(src);
        for (char t : types) {
            if (t == 'F' || t == 'D') out.push_back(JV::F(r.next_double()));
            else out.push_back(trunc_int(t, r.next_int()));
        }
    } else {
        for (size_t i = 0; i < types.size(); i++) {
            u64 a = src + i * 8;
            char t = types[i];
            if (t == 'F') out.push_back(JV::F(rd<float>(a)));
            else if (t == 'D') out.push_back(JV::F(rd<double>(a)));
            else out.push_back(trunc_int(t, rd<u64>(a)));
        }
    }
    return out;
}

static u64 g_env_ptr, g_vm_ptr;

static JV invoke(JMethod *m, JObject *self, const std::vector<JV> &args) {
    if (m->impl) return m->impl(self, args);
    if (m->native_fn) {
        std::vector<char> types;
        char ret;
        parse_sig(m->sig, types, ret);
        std::vector<u64> ia{g_env_ptr, gptr(self)};
        std::vector<u64> va;
        for (size_t i = 0; i < types.size(); i++) {
            if (types[i] == 'F') va.push_back(fbits((float)args[i].d));
            else if (types[i] == 'D') va.push_back(dbits(args[i].d));
            else ia.push_back(args[i].l);
        }
        u64 vr = 0;
        u64 r = call_guest_fp(m->native_fn, ia, va, &vr);
        if (ret == 'F') { float f; u32 b = (u32)vr; memcpy(&f, &b, 4); return JV::F(f); }
        if (ret == 'D') { double d; memcpy(&d, &vr, 8); return JV::F(d); }
        return JV::I((i64)r);
    }
    if (!m->warned) {
        m->warned = true;
        glog("[jni] not implemented: %s%s.%s%s\n", m->is_static ? "static " : "", m->cls->name.c_str(), m->name.c_str(), m->sig.c_str());
    }
    // unimplemented methods returning a String give "" rather than null (null strings crash
    // the game's string handling, an empty one is usually harmless)
    if (m->sig.size() > 18 && m->sig.compare(m->sig.size() - 18, 18, ")Ljava/lang/String;") == 0) return JV::O(jni_string(""));
    return JV();
}

static void set_ret(Ctx &c, char ret, JV v) {
    switch (ret) {
    case 'F': c.set_s(0, (float)v.d); break;
    case 'D': c.set_d(0, v.d); break;
    case 'V': break;
    default: c.set_x(0, v.l); break;
    }
}

// CallXMethod family: S = static, N = nonvirtual, mode 0/1/2 = ... / V / A
template <bool S, bool N, int MODE> static void call_method(Ctx &c) {
    u64 obj = c.x(1);
    int named = N ? 4 : 3;
    JMethod *m = (JMethod *)c.x(N ? 3 : 2);
    if (!m) { glog("[jni] call with a null method id\n"); c.set_x(0, 0); return; }
    std::vector<JV> args = read_args(c, m->sig, MODE, named, c.x(named));
    std::vector<char> types;
    char ret;
    parse_sig(m->sig, types, ret);
    JObject *self = S ? nullptr : J(obj);
    // virtual dispatch: an object of a subclass may override
    if (!S && !N && self && self->cls && self->cls != m->cls) {
        JMethod *o = self->cls->method(m->name, m->sig, false);
        if (o->impl || o->native_fn) m = o;
    }
    JV r = invoke(m, S ? (JObject *)J(obj) : self, args);
    if (g_trace) glog("[jni] call %s.%s%s -> %llx\n", m->cls->name.c_str(), m->name.c_str(), m->sig.c_str(), (unsigned long long)r.l);
    set_ret(c, ret, r);
}

// ---- fields -----------------------------------------------------------------------------------
static bool jni_log_lookups() { static bool on = getenv("TSTO_JNI_LOG") != nullptr; return on; }
static JField *get_field(JClass *cls, const char *name, const char *sig, bool st) {
    std::lock_guard<std::recursive_mutex> lk(jmutex);
    if (jni_log_lookups()) glog("[jni] Get%sFieldID %s.%s %s\n", st ? "Static" : "", cls->name.c_str(), name, sig);
    std::string key = std::string(name) + ":" + sig;
    auto it = cls->jfields.find(key);
    if (it != cls->jfields.end()) return it->second;
    JField *f = new JField{cls, name, sig, st};
    cls->jfields[key] = f;
    return f;
}
static JV field_val(JObject *o, JField *f) {
    std::lock_guard<std::recursive_mutex> lk(jmutex);
    auto &mp = f->is_static ? f->cls->statics : o->fields;
    auto it = mp.find(f->name);
    if (it == mp.end()) {
        glog("[jni] field %s.%s (%s) read before being set\n", f->cls->name.c_str(), f->name.c_str(), f->sig.c_str());
        mp[f->name] = JV();
        return JV();
    }
    return it->second;
}
template <char T, bool S> static void get_field_fn(Ctx &c) {
    JField *f = (JField *)c.x(2);
    JV v = field_val(S ? nullptr : J(c.x(1)), f);
    set_ret(c, T, T == 'F' || T == 'D' ? v : trunc_int(T == 'L' ? 'J' : T, v.l));
}
template <char T, bool S> static void set_field_fn(Ctx &c) {
    JField *f = (JField *)c.x(2);
    JV v = (T == 'F') ? JV::F(c.s(0)) : (T == 'D') ? JV::F(c.d(0)) : trunc_int(T == 'L' ? 'J' : T, c.x(3));
    std::lock_guard<std::recursive_mutex> lk(jmutex);
    if (S) f->cls->statics[f->name] = v;
    else J(c.x(1))->fields[f->name] = v;
}

// ---- arrays -----------------------------------------------------------------------------------
template <char T> static void new_array(Ctx &c) { c.set_x(0, gptr(jni_array(T, (size_t)(i32)c.x(1)))); }
template <char T> static void get_elems(Ctx &c) {
    JObject *a = J(c.x(1));
    if (c.x(2)) wr<u8>(c.x(2), 0);
    c.set_x(0, a ? gptr(a->data.data()) : 0);
}
static void release_elems(Ctx &) {}
template <char T> static void get_region(Ctx &c) {
    JObject *a = J(c.x(1));
    size_t es = elem_size(T), start = (size_t)(i32)c.x(2), len = (size_t)(i32)c.x(3);
    if (a && start + len <= a->length) memcpy((void *)c.x(4), a->data.data() + start * es, len * es);
}
template <char T> static void set_region(Ctx &c) {
    JObject *a = J(c.x(1));
    size_t es = elem_size(T), start = (size_t)(i32)c.x(2), len = (size_t)(i32)c.x(3);
    if (a && start + len <= a->length) memcpy(a->data.data() + start * es, (void *)c.x(4), len * es);
}

// ---- the table ----------------------------------------------------------------------------------
static const char *k_names[233] = {
    "reserved0", "reserved1", "reserved2", "reserved3", "GetVersion", "DefineClass", "FindClass",
    "FromReflectedMethod", "FromReflectedField", "ToReflectedMethod", "GetSuperclass", "IsAssignableFrom",
    "ToReflectedField", "Throw", "ThrowNew", "ExceptionOccurred", "ExceptionDescribe", "ExceptionClear",
    "FatalError", "PushLocalFrame", "PopLocalFrame", "NewGlobalRef", "DeleteGlobalRef", "DeleteLocalRef",
    "IsSameObject", "NewLocalRef", "EnsureLocalCapacity", "AllocObject", "NewObject", "NewObjectV", "NewObjectA",
    "GetObjectClass", "IsInstanceOf", "GetMethodID"};

static u64 table[233];
static u64 env_struct[1], vm_table[8], vm_struct[1];

static void unimpl(Ctx &c) {
    glog("[jni] JNIEnv function #%u (%s) not implemented\n", c.svc, cpu_host_name(c.svc));
    cpu_dump(c, "jni");
    exit(1);
}

static bool is_instance(JObject *o, JClass *k) {
    if (!o) return true;
    if (!k) return false;
    for (JClass *c = o->cls; c; c = c->super) if (c == k) return true;
    return false;
}

#define T(i, fn) table[i] = cpu_register_host("JNI:" #fn, fn)
#define TL(i, name, ...) table[i] = cpu_register_host("JNI:" name, (HostFn)(__VA_ARGS__))

static std::map<std::string, u64> natives;   // "class.name" -> guest function

void jni_init() {
    char tmp[64];
    for (int i = 0; i < 233; i++) {
        const char *n = i < 34 && k_names[i] ? k_names[i] : nullptr;
        if (!n) { snprintf(tmp, sizeof tmp, "JNI#%d", i); n = strdup(tmp); }
        table[i] = cpu_register_host(n, unimpl);
    }
    TL(4, "GetVersion", [](Ctx &c) { c.set_x(0, 0x00010006); });
    TL(6, "FindClass", [](Ctx &c) {
        std::string n = gstr(c.x(1));
        for (auto &ch : n) if (ch == '.') ch = '/';
        if (jni_log_lookups()) glog("[jni] FindClass %s\n", n.c_str());
        c.set_x(0, gptr(jni_class(n)));
    });
    TL(10, "GetSuperclass", [](Ctx &c) { JClass *k = (JClass *)J(c.x(1)); c.set_x(0, gptr(k ? k->super : nullptr)); });
    TL(11, "IsAssignableFrom", [](Ctx &c) { c.set_x(0, 1); });
    TL(13, "Throw", [](Ctx &c) { glog("[jni] Throw\n"); c.set_x(0, 0); });
    TL(14, "ThrowNew", [](Ctx &c) { glog("[jni] ThrowNew %s: %s\n", ((JClass *)J(c.x(1)))->name.c_str(), gstr(c.x(2))); c.set_x(0, 0); });
    TL(15, "ExceptionOccurred", [](Ctx &c) { c.set_x(0, 0); });
    TL(16, "ExceptionDescribe", [](Ctx &) {});
    TL(17, "ExceptionClear", [](Ctx &) {});
    TL(18, "FatalError", [](Ctx &c) { glog("[jni] FatalError: %s\n", gstr(c.x(1))); cpu_dump(c, "FatalError"); exit(1); });
    TL(19, "PushLocalFrame", [](Ctx &c) { c.set_x(0, 0); });
    TL(20, "PopLocalFrame", [](Ctx &c) { c.set_x(0, c.x(1)); });
    TL(21, "NewGlobalRef", [](Ctx &c) { c.set_x(0, c.x(1)); });
    TL(22, "DeleteGlobalRef", [](Ctx &) {});
    TL(23, "DeleteLocalRef", [](Ctx &) {});
    TL(24, "IsSameObject", [](Ctx &c) { c.set_x(0, c.x(1) == c.x(2)); });
    TL(25, "NewLocalRef", [](Ctx &c) { c.set_x(0, c.x(1)); });
    TL(26, "EnsureLocalCapacity", [](Ctx &c) { c.set_x(0, 0); });
    TL(27, "AllocObject", [](Ctx &c) { JObject *o = new JObject; o->cls = (JClass *)J(c.x(1)); c.set_x(0, gptr(o)); });
    // NewObject: run the constructor <init> if we implemented one
    TL(28, "NewObject", [](Ctx &c) {
        JClass *k = (JClass *)J(c.x(1));
        JMethod *m = (JMethod *)c.x(2);
        JObject *o = new JObject;
        o->cls = k;
        invoke(m, o, read_args(c, m->sig, 0, 3, 0));
        c.set_x(0, gptr(o));
    });
    TL(29, "NewObjectV", [](Ctx &c) {
        JClass *k = (JClass *)J(c.x(1));
        JMethod *m = (JMethod *)c.x(2);
        JObject *o = new JObject;
        o->cls = k;
        invoke(m, o, read_args(c, m->sig, 1, 3, c.x(3)));
        c.set_x(0, gptr(o));
    });
    TL(30, "NewObjectA", [](Ctx &c) {
        JClass *k = (JClass *)J(c.x(1));
        JMethod *m = (JMethod *)c.x(2);
        JObject *o = new JObject;
        o->cls = k;
        invoke(m, o, read_args(c, m->sig, 2, 3, c.x(3)));
        c.set_x(0, gptr(o));
    });
    TL(31, "GetObjectClass", [](Ctx &c) { JObject *o = J(c.x(1)); c.set_x(0, gptr(o ? o->cls : nullptr)); });
    TL(32, "IsInstanceOf", [](Ctx &c) { c.set_x(0, is_instance(J(c.x(1)), (JClass *)J(c.x(2)))); });
    TL(33, "GetMethodID", [](Ctx &c) {
        JClass *k = (JClass *)J(c.x(1));
        if (jni_log_lookups()) glog("[jni] GetMethodID %s.%s%s\n", k->name.c_str(), gstr(c.x(2)), gstr(c.x(3)));
        c.set_x(0, gptr(k->method(gstr(c.x(2)), gstr(c.x(3)), false)));
    });
    TL(113, "GetStaticMethodID", [](Ctx &c) {
        JClass *k = (JClass *)J(c.x(1));
        if (jni_log_lookups()) glog("[jni] GetStaticMethodID %s.%s%s\n", k->name.c_str(), gstr(c.x(2)), gstr(c.x(3)));
        c.set_x(0, gptr(k->method(gstr(c.x(2)), gstr(c.x(3)), true)));
    });

    // Call<Type>Method[V|A]: 34..63 virtual, 64..93 nonvirtual, 114..143 static
    for (int t = 0; t < 10; t++) {
        table[34 + t * 3 + 0] = cpu_register_host("JNI:CallMethod", call_method<false, false, 0>);
        table[34 + t * 3 + 1] = cpu_register_host("JNI:CallMethodV", call_method<false, false, 1>);
        table[34 + t * 3 + 2] = cpu_register_host("JNI:CallMethodA", call_method<false, false, 2>);
        table[64 + t * 3 + 0] = cpu_register_host("JNI:CallNonvirtualMethod", call_method<false, true, 0>);
        table[64 + t * 3 + 1] = cpu_register_host("JNI:CallNonvirtualMethodV", call_method<false, true, 1>);
        table[64 + t * 3 + 2] = cpu_register_host("JNI:CallNonvirtualMethodA", call_method<false, true, 2>);
        table[114 + t * 3 + 0] = cpu_register_host("JNI:CallStaticMethod", call_method<true, false, 0>);
        table[114 + t * 3 + 1] = cpu_register_host("JNI:CallStaticMethodV", call_method<true, false, 1>);
        table[114 + t * 3 + 2] = cpu_register_host("JNI:CallStaticMethodA", call_method<true, false, 2>);
    }

    TL(94, "GetFieldID", [](Ctx &c) { c.set_x(0, gptr(get_field((JClass *)J(c.x(1)), gstr(c.x(2)), gstr(c.x(3)), false))); });
    TL(144, "GetStaticFieldID", [](Ctx &c) { c.set_x(0, gptr(get_field((JClass *)J(c.x(1)), gstr(c.x(2)), gstr(c.x(3)), true))); });
    static const char FT[9] = {'L', 'Z', 'B', 'C', 'S', 'I', 'J', 'F', 'D'};
    HostFn gets[9] = {get_field_fn<'L', false>, get_field_fn<'Z', false>, get_field_fn<'B', false>, get_field_fn<'C', false>,
                      get_field_fn<'S', false>, get_field_fn<'I', false>, get_field_fn<'J', false>, get_field_fn<'F', false>,
                      get_field_fn<'D', false>};
    HostFn sets[9] = {set_field_fn<'L', false>, set_field_fn<'Z', false>, set_field_fn<'B', false>, set_field_fn<'C', false>,
                      set_field_fn<'S', false>, set_field_fn<'I', false>, set_field_fn<'J', false>, set_field_fn<'F', false>,
                      set_field_fn<'D', false>};
    HostFn sgets[9] = {get_field_fn<'L', true>, get_field_fn<'Z', true>, get_field_fn<'B', true>, get_field_fn<'C', true>,
                       get_field_fn<'S', true>, get_field_fn<'I', true>, get_field_fn<'J', true>, get_field_fn<'F', true>,
                       get_field_fn<'D', true>};
    HostFn ssets[9] = {set_field_fn<'L', true>, set_field_fn<'Z', true>, set_field_fn<'B', true>, set_field_fn<'C', true>,
                       set_field_fn<'S', true>, set_field_fn<'I', true>, set_field_fn<'J', true>, set_field_fn<'F', true>,
                       set_field_fn<'D', true>};
    for (int i = 0; i < 9; i++) {
        (void)FT;
        table[95 + i] = cpu_register_host("JNI:GetField", gets[i]);
        table[104 + i] = cpu_register_host("JNI:SetField", sets[i]);
        table[145 + i] = cpu_register_host("JNI:GetStaticField", sgets[i]);
        table[154 + i] = cpu_register_host("JNI:SetStaticField", ssets[i]);
    }

    // strings
    TL(163, "NewString", [](Ctx &c) { c.set_x(0, gptr(jni_string(from16((const u16 *)c.x(1), (size_t)(i32)c.x(2))))); });
    TL(164, "GetStringLength", [](Ctx &c) { c.set_x(0, to16(jni_str(c.x(1))).size()); });
    TL(165, "GetStringChars", [](Ctx &c) {
        std::u16string s = to16(jni_str(c.x(1)));
        u16 *b = (u16 *)gmalloc((s.size() + 1) * 2);
        memcpy(b, s.data(), s.size() * 2);
        b[s.size()] = 0;
        if (c.x(2)) wr<u8>(c.x(2), 1);
        c.set_x(0, gptr(b));
    });
    TL(166, "ReleaseStringChars", [](Ctx &c) { gfree((void *)c.x(2)); });
    TL(167, "NewStringUTF", [](Ctx &c) { c.set_x(0, c.x(1) ? gptr(jni_string(gstr(c.x(1)))) : 0); });
    TL(168, "GetStringUTFLength", [](Ctx &c) { c.set_x(0, jni_str(c.x(1)).size()); });
    TL(169, "GetStringUTFChars", [](Ctx &c) {
        if (!c.x(1)) { c.set_x(0, 0); return; }
        if (c.x(2)) wr<u8>(c.x(2), 1);
        c.set_x(0, gptr(gstrdup(jni_str(c.x(1)).c_str())));
    });
    TL(170, "ReleaseStringUTFChars", [](Ctx &c) { gfree((void *)c.x(2)); });
    TL(220, "GetStringRegion", [](Ctx &c) {
        std::u16string s = to16(jni_str(c.x(1)));
        size_t st = (size_t)(i32)c.x(2), n = (size_t)(i32)c.x(3);
        if (st + n <= s.size()) memcpy((void *)c.x(4), s.data() + st, n * 2);
    });
    TL(221, "GetStringUTFRegion", [](Ctx &c) {
        std::u16string s = to16(jni_str(c.x(1)));
        size_t st = (size_t)(i32)c.x(2), n = (size_t)(i32)c.x(3);
        std::string o = from16((const u16 *)s.data() + st, n);
        memcpy((void *)c.x(4), o.c_str(), o.size() + 1);
    });
    TL(224, "GetStringCritical", [](Ctx &c) {
        std::u16string s = to16(jni_str(c.x(1)));
        u16 *b = (u16 *)gmalloc((s.size() + 1) * 2);
        memcpy(b, s.data(), s.size() * 2);
        b[s.size()] = 0;
        c.set_x(0, gptr(b));
    });
    TL(225, "ReleaseStringCritical", [](Ctx &c) { gfree((void *)c.x(2)); });

    // arrays
    TL(171, "GetArrayLength", [](Ctx &c) { JObject *a = J(c.x(1)); c.set_x(0, a ? a->length : 0); });
    TL(172, "NewObjectArray", [](Ctx &c) {
        JObject *a = jni_array('L', (size_t)(i32)c.x(1));
        for (auto &o : a->objs) o = J(c.x(3));
        c.set_x(0, gptr(a));
    });
    TL(173, "GetObjectArrayElement", [](Ctx &c) { JObject *a = J(c.x(1)); size_t i = (size_t)(i32)c.x(2); c.set_x(0, a && i < a->objs.size() ? gptr(a->objs[i]) : 0); });
    TL(174, "SetObjectArrayElement", [](Ctx &c) { JObject *a = J(c.x(1)); size_t i = (size_t)(i32)c.x(2); if (a && i < a->objs.size()) a->objs[i] = J(c.x(3)); });
    const char PT[8] = {'Z', 'B', 'C', 'S', 'I', 'J', 'F', 'D'};
    HostFn na[8] = {new_array<'Z'>, new_array<'B'>, new_array<'C'>, new_array<'S'>, new_array<'I'>, new_array<'J'>, new_array<'F'>, new_array<'D'>};
    HostFn ge[8] = {get_elems<'Z'>, get_elems<'B'>, get_elems<'C'>, get_elems<'S'>, get_elems<'I'>, get_elems<'J'>, get_elems<'F'>, get_elems<'D'>};
    HostFn gr[8] = {get_region<'Z'>, get_region<'B'>, get_region<'C'>, get_region<'S'>, get_region<'I'>, get_region<'J'>, get_region<'F'>, get_region<'D'>};
    HostFn sr[8] = {set_region<'Z'>, set_region<'B'>, set_region<'C'>, set_region<'S'>, set_region<'I'>, set_region<'J'>, set_region<'F'>, set_region<'D'>};
    for (int i = 0; i < 8; i++) {
        (void)PT;
        table[175 + i] = cpu_register_host("JNI:NewArray", na[i]);
        table[183 + i] = cpu_register_host("JNI:GetArrayElements", ge[i]);
        table[191 + i] = cpu_register_host("JNI:ReleaseArrayElements", release_elems);
        table[199 + i] = cpu_register_host("JNI:GetArrayRegion", gr[i]);
        table[207 + i] = cpu_register_host("JNI:SetArrayRegion", sr[i]);
    }
    TL(222, "GetPrimitiveArrayCritical", [](Ctx &c) { JObject *a = J(c.x(1)); if (c.x(2)) wr<u8>(c.x(2), 0); c.set_x(0, a ? gptr(a->data.data()) : 0); });
    TL(223, "ReleasePrimitiveArrayCritical", [](Ctx &) {});

    TL(215, "RegisterNatives", [](Ctx &c) {
        JClass *k = (JClass *)J(c.x(1));
        u64 m = c.x(2);
        int n = (int)c.x(3);
        for (int i = 0; i < n; i++, m += 24) {
            std::string name = gstr(rd<u64>(m)), sig = gstr(rd<u64>(m + 8));
            u64 fn = rd<u64>(m + 16);
            JMethod *jm = k->method(name, sig, true);
            jm->native_fn = fn;
            natives[k->name + "." + name] = fn;
        }
        glog("[jni] RegisterNatives %s: %d methods\n", k->name.c_str(), n);
        c.set_x(0, 0);
    });
    TL(216, "UnregisterNatives", [](Ctx &c) { c.set_x(0, 0); });
    TL(217, "MonitorEnter", [](Ctx &c) { c.set_x(0, 0); });
    TL(218, "MonitorExit", [](Ctx &c) { c.set_x(0, 0); });
    TL(219, "GetJavaVM", [](Ctx &c) { wr<u64>(c.x(1), g_vm_ptr); c.set_x(0, 0); });
    TL(226, "NewWeakGlobalRef", [](Ctx &c) { c.set_x(0, c.x(1)); });
    TL(227, "DeleteWeakGlobalRef", [](Ctx &) {});
    TL(228, "ExceptionCheck", [](Ctx &c) { c.set_x(0, 0); });
    TL(229, "NewDirectByteBuffer", [](Ctx &c) {
        JObject *o = jni_new("java/nio/ByteBuffer");
        o->host = (void *)c.x(1);
        o->length = c.x(2);
        c.set_x(0, gptr(o));
    });
    TL(230, "GetDirectBufferAddress", [](Ctx &c) { JObject *o = J(c.x(1)); c.set_x(0, o ? gptr(o->host) : 0); });
    TL(231, "GetDirectBufferCapacity", [](Ctx &c) { JObject *o = J(c.x(1)); c.set_x(0, o ? o->length : 0); });
    TL(232, "GetObjectRefType", [](Ctx &c) { c.set_x(0, 2); });

    env_struct[0] = gptr(table);
    g_env_ptr = gptr(env_struct);

    for (int i = 0; i < 8; i++) vm_table[i] = cpu_register_host("JavaVM:unimplemented", unimpl);
    vm_table[3] = cpu_register_host("JavaVM:DestroyJavaVM", [](Ctx &c) { c.set_x(0, 0); });
    vm_table[4] = cpu_register_host("JavaVM:AttachCurrentThread", [](Ctx &c) { if (c.x(1)) wr<u64>(c.x(1), g_env_ptr); c.set_x(0, 0); });
    vm_table[5] = cpu_register_host("JavaVM:DetachCurrentThread", [](Ctx &c) { c.set_x(0, 0); });
    vm_table[6] = cpu_register_host("JavaVM:GetEnv", [](Ctx &c) { if (c.x(1)) wr<u64>(c.x(1), g_env_ptr); c.set_x(0, 0); });
    vm_table[7] = cpu_register_host("JavaVM:AttachCurrentThreadAsDaemon", [](Ctx &c) { if (c.x(1)) wr<u64>(c.x(1), g_env_ptr); c.set_x(0, 0); });
    vm_struct[0] = gptr(vm_table);
    g_vm_ptr = gptr(vm_struct);

    register_java_classes();
}

u64 jni_env() { return g_env_ptr; }
u64 jni_vm() { return g_vm_ptr; }

static std::string mangle(const std::string &s) {
    std::string o;
    for (char ch : s) {
        if (ch == '/') o += '_';
        else if (ch == '_') o += "_1";
        else if (ch == '$') o += "_00024";
        else o += ch;
    }
    return o;
}
static u64 find_native(const char *cls, const char *name) {
    auto it = natives.find(std::string(cls) + "." + name);
    if (it != natives.end()) return it->second;
    std::string sym = "Java_" + mangle(cls) + "_" + mangle(name);
    return elf_sym_global(sym.c_str());
}
u64 jni_call_native_obj(const char *cls, const char *name, JObject *self, std::vector<u64> args, std::vector<u64> vbits) {
    u64 fn = find_native(cls, name);
    if (!fn) { glog("[jni] native %s.%s not found\n", cls, name); return 0; }
    std::vector<u64> a{g_env_ptr, gptr(self)};
    a.insert(a.end(), args.begin(), args.end());
    return call_guest_fp(fn, a, vbits);
}
bool jni_has_native(const char *cls, const char *name) { return find_native(cls, name) != 0; }
u64 jni_call_native(const char *cls, const char *name, std::vector<u64> args, std::vector<u64> vbits) {
    u64 fn = find_native(cls, name);
    if (!fn) { glog("[jni] native %s.%s not found\n", cls, name); return 0; }
    std::vector<u64> a{g_env_ptr, gptr(jni_class(cls))};
    a.insert(a.end(), args.begin(), args.end());
    return call_guest_fp(fn, a, vbits);
}
