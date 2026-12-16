// CHI node stub for the OIS shim (2026-12-16). Sits at a CamX node library's path
// (/{odm,vendor}/lib64/camera/components/<name>.so: a ROM installs it there, the research setup bind-mounts it);
// forwards everything to the real library, which proprietary-files.txt moves to /odm/lib64/hw/oisshim/<name>.so,
// and reports the node's sessions, stream state and CamX's node data interface to
// the shim core (oisshim_node_* in /odm/lib64/hw/camera.oemlayer.so, see oisshim.c). One copy per node: each copy is
// its own instance with its own real callbacks. Without an active core (oisshim_node_ok), it only forwards.
#include <android/log.h>
#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TAG "OisShim"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

#define CORE "/odm/lib64/hw/camera.oemlayer.so"
#define REAL_DIR "/odm/lib64/hw/oisshim"

typedef int32_t CDKResult;
typedef void (*PfnEntry)(void* callbacks);
typedef CDKResult (*PfnInfo)(void* info);
typedef void (*PfnSetIface)(void* iface);

// ChiNodeCallbacks as filled by ChiNodeEntry (verified against com.qti.node.eisv3.so): only the five slots this
// stub wraps are named; the rest is forwarded untouched in place. The blob's own size gate is 0x138 bytes.
typedef struct chi_node_callbacks {
    void* reserved0[4];
    PfnInfo create;
    PfnInfo destroy;
    void* reserved1[7];
    PfnSetIface set_interface;
    void* reserved2[3];
    PfnInfo stream_on;
    PfnInfo stream_off;
    void* reserved3[20];
} chi_node_callbacks_t;
_Static_assert(offsetof(chi_node_callbacks_t, create) == 0x20, "ChiNodeCallbacks.create");
_Static_assert(offsetof(chi_node_callbacks_t, destroy) == 0x28, "ChiNodeCallbacks.destroy");
_Static_assert(offsetof(chi_node_callbacks_t, set_interface) == 0x68, "ChiNodeCallbacks.set_interface");
_Static_assert(offsetof(chi_node_callbacks_t, stream_on) == 0x88, "ChiNodeCallbacks.stream_on");
_Static_assert(offsetof(chi_node_callbacks_t, stream_off) == 0x90, "ChiNodeCallbacks.stream_off");
_Static_assert(sizeof(chi_node_callbacks_t) == 0x138, "ChiNodeCallbacks size");

// CHINodeDataInterf as handed to set_interface (copied 1:1 by ChiNodeUtils::SetNodeInterface in the nodes).
typedef struct chi_node_data_interf {
    uint32_t size;
    uint32_t reserved_pad;
    void* reserved[13];
    void* get_data_source;
    void* get_data;
    void* put_data_source;
    void* put_data;
} chi_node_data_interf_t;
_Static_assert(offsetof(chi_node_data_interf_t, get_data_source) == 0x70, "CHINodeDataInterf.get_data_source");
_Static_assert(offsetof(chi_node_data_interf_t, get_data) == 0x78, "CHINodeDataInterf.get_data");
_Static_assert(offsetof(chi_node_data_interf_t, put_data_source) == 0x80, "CHINodeDataInterf.put_data_source");
_Static_assert(offsetof(chi_node_data_interf_t, put_data) == 0x88, "CHINodeDataInterf.put_data");

// The create info carries the session and the node; the destroy/stream infos carry just the session.
typedef struct node_create_info {
    void* reserved0;
    void* session;
    void* node;
} node_create_info_t;
typedef struct node_session_info {
    void* reserved0;
    void* session;
} node_session_info_t;

static char g_name[64];
static PfnInfo real_create, real_destroy, real_streamon, real_streamoff;
static PfnSetIface real_setiface;
static void (*core_iface)(void*, void*, void*, void*);
static void (*core_create)(void*, void*, const char*);
static void (*core_stream)(void*, int);
static void (*core_destroy)(void*);

static CDKResult my_create(void* infov) {
    CDKResult r = real_create(infov);
    if (r == 0 && core_create) {
        node_create_info_t* info = (node_create_info_t*)infov;
        core_create(info->session, info->node, g_name);
    }
    return r;
}

static CDKResult my_destroy(void* infov) {
    if (core_destroy) core_destroy(((node_session_info_t*)infov)->session);
    return real_destroy(infov);
}

static CDKResult my_streamon(void* infov) {
    CDKResult r = real_streamon ? real_streamon(infov) : 0;
    if (core_stream) core_stream(((node_session_info_t*)infov)->session, 1);
    return r;
}

static CDKResult my_streamoff(void* infov) {
    if (core_stream) core_stream(((node_session_info_t*)infov)->session, 0);
    return real_streamoff ? real_streamoff(infov) : 0;
}

static void my_setiface(void* ifacev) {
    chi_node_data_interf_t* iface = (chi_node_data_interf_t*)ifacev;
    if (core_iface && iface->size >= offsetof(chi_node_data_interf_t, put_data) + sizeof(void*))
        core_iface(iface->get_data_source, iface->get_data, iface->put_data_source, iface->put_data);
    real_setiface(ifacev);
}

static void no_core(void) {
    core_iface = NULL;
    core_create = NULL;
    core_stream = NULL;
    core_destroy = NULL;
}

__attribute__((visibility("default"))) void ChiNodeEntry(void* callbacks) {
    Dl_info di;
    const char* base = "?";
    if (dladdr((void*)ChiNodeEntry, &di) && di.dli_fname) {
        base = strrchr(di.dli_fname, '/');
        base = base ? base + 1 : di.dli_fname;
    }
    snprintf(g_name, sizeof(g_name), "%s", base);
    char real[256] = "";
    snprintf(real, sizeof(real), "%s/%s", REAL_DIR, base);
    void* h = dlopen(real, RTLD_NOW | RTLD_LOCAL);
    PfnEntry entry = h ? (PfnEntry)dlsym(h, "ChiNodeEntry") : NULL;
    if (!entry) {
        LOGE("%s: can't load the real library from %s: %s", g_name, real, dlerror());
        return;  // leaves the callbacks empty: CamX treats the node as unavailable
    }
    entry(callbacks);
    void* core = dlopen(CORE, RTLD_NOW | RTLD_NOLOAD);
    if (!core) core = dlopen(CORE, RTLD_NOW);  // same path, same instance as libhardware's
    int (*node_ok)(const char*) = NULL;
    if (core) {
        core_iface = dlsym(core, "oisshim_node_iface");
        core_create = dlsym(core, "oisshim_node_create");
        core_stream = dlsym(core, "oisshim_node_stream");
        core_destroy = dlsym(core, "oisshim_node_destroy");
        node_ok = dlsym(core, "oisshim_node_ok");
    }
    if (!core_iface || !core_create || !core_stream || !core_destroy || !node_ok) {
        LOGE("%s: no shim core in %s; forwarding only", g_name, CORE);
        no_core();
        return;
    }
    if (!node_ok(real)) {
        LOGW("%s: the shim core is off; forwarding only", g_name);
        no_core();
        return;
    }
    chi_node_callbacks_t* cb = (chi_node_callbacks_t*)callbacks;
    real_create = cb->create;
    real_destroy = cb->destroy;
    real_setiface = cb->set_interface;
    real_streamon = cb->stream_on;
    real_streamoff = cb->stream_off;
    if (!real_create || !real_destroy || !real_setiface) {
        LOGE("%s: callbacks missing; forwarding only", g_name);
        no_core();
        return;
    }
    cb->create = my_create;
    cb->destroy = my_destroy;
    cb->set_interface = my_setiface;
    cb->stream_on = my_streamon;
    cb->stream_off = my_streamoff;
    LOGI("%s wrapped (real %s)", g_name, real);
}
