/*
 * The shim that makes a Java contract a loadable Xmip module.
 *
 * The C entrypoint, contract table and lifecycle live here, as in the C
 * contract; the judgement is forwarded to xmip.contract.Contract through JNI.
 * The JVM is hosted in-process (owner, 2026-09-07) through JNI's Invocation
 * API, which the foreign function and memory API does not replace: it calls
 * C from Java, and neither creates a JVM nor exports a C entrypoint. The
 * JVM's library is loaded at `start`, never linked, so the module builds
 * without a JDK to link against and runs against whichever JVM
 * XMIP_JVM_LIBRARY names, or the one under JAVA_HOME. The class path is
 * XMIP_JAVA_CLASSPATH, or the current directory; the contract class and its
 * methods are found once, at `start`, and a call that needs them while they
 * are not found answers XMIP_E_INTERNAL with the reason.
 *
 * One JVM per process is a JNI rule, so a second module instance attaches to
 * the JVM the first created rather than creating another.
 *
 * C23 (ISO/IEC 9899:2024) in the part of it MSVC's C compiler takes under
 * /std:clatest: attributes and designated initializers, not nullptr or
 * constexpr.
 */

#include "xmip_module.h"

#include <jni.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#define JVM_DEFAULT "bin\\server\\jvm.dll"
#define PATH_SEP "\\"
#elif defined(__APPLE__)
#include <dlfcn.h>
#define JVM_DEFAULT "lib/server/libjvm.dylib"
#define PATH_SEP "/"
#else
#include <dlfcn.h>
#define JVM_DEFAULT "lib/server/libjvm.so"
#define PATH_SEP "/"
#endif

/* The JNI version the shim asks of the JVM: JDK 24's, the newest jni.h names. */
#define XMIP_JNI_VERSION JNI_VERSION_24

#define XMIP_JAVA_MESSAGE_MAX 512

typedef jint(JNICALL *CreateJavaVM)(JavaVM **, void **, void *);
typedef jint(JNICALL *GetCreatedJavaVMs)(JavaVM **, jsize, jsize *);

/* A symbol's address, until the caller converts it to the type it has. */
typedef void (*Entry)(void);

typedef struct
{
    char *descriptor;
    size_t descriptor_len;
} Contract;

typedef struct
{
    JavaVM *jvm;
    /* xmip.contract.Contract, a global reference, and its two methods. */
    jclass contract_class;
    jmethodID validate_method;
    jmethodID implies_method;
    XmipDiagnostic diagnostic;
    char message[XMIP_JAVA_MESSAGE_MAX];
    char error[XMIP_JAVA_MESSAGE_MAX];
    char implied[XMIP_JAVA_MESSAGE_MAX];
} State;

static XmipStr str_of(const char *text, size_t len)
{
    return (XmipStr){.ptr = (const uint8_t *)text, .len = len};
}

/* A borrowed XmipStr over a null-terminated string. */
static XmipStr literal(const char *text)
{
    return str_of(text, strlen(text));
}

static void fail(State *s, const char *what)
{
    strncpy(s->error, what, XMIP_JAVA_MESSAGE_MAX - 1);
    s->error[XMIP_JAVA_MESSAGE_MAX - 1] = '\0';
}

static Entry load_symbol(const char *library, const char *name)
{
#if defined(_WIN32)
    HMODULE handle = LoadLibraryA(library);
    if (handle == NULL)
    {
        return NULL;
    }
    return (Entry)GetProcAddress(handle, name);
#else
    void *handle = dlopen(library, RTLD_NOW | RTLD_GLOBAL);
    if (handle == NULL)
    {
        return NULL;
    }
    /*
     * dlsym gives a function's address as an object pointer of the same
     * representation (POSIX); ISO C converts the one to the other only by
     * copying it.
     */
    void *address = dlsym(handle, name);
    Entry entry;
    static_assert(sizeof entry == sizeof address);
    memcpy(&entry, &address, sizeof entry);
    return entry;
#endif
}

/* Where the JVM library is: named outright, or under JAVA_HOME. */
static bool jvm_library(char *out, size_t cap)
{
    const char *named = getenv("XMIP_JVM_LIBRARY");
    if (named && *named)
    {
        snprintf(out, cap, "%s", named);
        return true;
    }
    const char *home = getenv("JAVA_HOME");
    if (home && *home)
    {
        snprintf(out, cap, "%s" PATH_SEP JVM_DEFAULT, home);
        return true;
    }
    return false;
}

static XmipStatus configure([[maybe_unused]] void *state, [[maybe_unused]] XmipStr toml)
{
    return XMIP_OK;
}

/* An attached JNIEnv for this thread, or NULL with the error recorded. */
static JNIEnv *attached(State *s)
{
    JNIEnv *env = NULL;
    if (s->jvm == NULL)
    {
        fail(s, "called before start");
        return NULL;
    }
    if ((*s->jvm)->GetEnv(s->jvm, (void **)&env, XMIP_JNI_VERSION) == JNI_OK)
    {
        return env;
    }
    if ((*s->jvm)->AttachCurrentThread(s->jvm, (void **)&env, NULL) != JNI_OK)
    {
        fail(s, "this thread could not attach to the JVM");
        return NULL;
    }
    return env;
}

/* The contract class and its methods, found once; false with the error recorded. */
static bool found(State *s)
{
    JNIEnv *env = attached(s);
    if (env == NULL)
    {
        return false;
    }
    jclass local = (*env)->FindClass(env, "xmip/contract/Contract");
    if (local == NULL)
    {
        (*env)->ExceptionClear(env);
        fail(s, "xmip.contract.Contract is not on the class path");
        return false;
    }
    s->validate_method = (*env)->GetStaticMethodID(
        env, local, "validate", "(Ljava/lang/String;[B)Ljava/lang/String;");
    s->implies_method = (*env)->GetStaticMethodID(
        env, local, "implies", "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
    if (s->validate_method == NULL || s->implies_method == NULL)
    {
        (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, local);
        fail(s, "the contract class lacks validate or implies");
        return false;
    }
    s->contract_class = (*env)->NewGlobalRef(env, local);
    (*env)->DeleteLocalRef(env, local);
    return s->contract_class != NULL;
}

static XmipStatus start(void *state)
{
    State *s = state;
    if (s->jvm != NULL)
    {
        return XMIP_OK;
    }
    char library[1024];
    if (!jvm_library(library, sizeof library))
    {
        fail(s, "no JVM: set XMIP_JVM_LIBRARY or JAVA_HOME");
        return XMIP_E_UNAVAILABLE;
    }
    GetCreatedJavaVMs created = (GetCreatedJavaVMs)load_symbol(library, "JNI_GetCreatedJavaVMs");
    CreateJavaVM create = (CreateJavaVM)load_symbol(library, "JNI_CreateJavaVM");
    if (created == NULL || create == NULL)
    {
        fail(s, "the JVM library could not be loaded");
        return XMIP_E_UNAVAILABLE;
    }
    jsize count = 0;
    if (created(&s->jvm, 1, &count) != JNI_OK || count == 0 || s->jvm == NULL)
    {
        const char *cp = getenv("XMIP_JAVA_CLASSPATH");
        char classpath[2048];
        snprintf(classpath, sizeof classpath, "-Djava.class.path=%s", (cp && *cp) ? cp : ".");
        JavaVMOption options[] = {{.optionString = classpath, .extraInfo = NULL}};
        JavaVMInitArgs args = {
            .version = XMIP_JNI_VERSION,
            .nOptions = 1,
            .options = options,
            .ignoreUnrecognized = JNI_TRUE,
        };
        JNIEnv *env = NULL;
        if (create(&s->jvm, (void **)&env, &args) != JNI_OK)
        {
            s->jvm = NULL;
            fail(s, "the JVM refused to start");
            return XMIP_E_UNAVAILABLE;
        }
    }
    /* A class not found is said by every call that needs it, as before. */
    found(s);
    return XMIP_OK;
}

static XmipStatus stop([[maybe_unused]] void *state)
{
    return XMIP_OK;
}

static XmipStatus load([[maybe_unused]] void *state, XmipStr descriptor, void **out_contract)
{
    if (out_contract == NULL)
    {
        return XMIP_E_INVALID;
    }
    Contract *contract = calloc(1, sizeof *contract);
    if (contract == NULL)
    {
        return XMIP_E_CAPACITY;
    }
    if (descriptor.len > 0)
    {
        contract->descriptor = malloc(descriptor.len + 1);
        if (contract->descriptor == NULL)
        {
            free(contract);
            return XMIP_E_CAPACITY;
        }
        memcpy(contract->descriptor, descriptor.ptr, descriptor.len);
        contract->descriptor[descriptor.len] = '\0';
        contract->descriptor_len = descriptor.len;
    }
    *out_contract = contract;
    return XMIP_OK;
}

static void release([[maybe_unused]] void *state, void *contract)
{
    Contract *c = contract;
    if (c == NULL)
    {
        return;
    }
    free(c->descriptor);
    free(c);
}

/* Call a static String method of the contract class; copies the answer into
 * `into`, returns 1 for a non-null answer, 0 for null, -1 on a JVM error. */
static int call_string(State *s, JNIEnv *env, jmethodID method, jobject first, jobject second,
                       char *into, size_t cap)
{
    if (s->contract_class == NULL)
    {
        /* start recorded why it was not found. */
        return -1;
    }
    jstring answer = (*env)->CallStaticObjectMethod(env, s->contract_class, method, first, second);
    if ((*env)->ExceptionCheck(env))
    {
        (*env)->ExceptionClear(env);
        fail(s, "the contract threw");
        return -1;
    }
    if (answer == NULL)
    {
        return 0;
    }
    const char *text = (*env)->GetStringUTFChars(env, answer, NULL);
    snprintf(into, cap, "%s", text ? text : "");
    (*env)->ReleaseStringUTFChars(env, answer, text);
    (*env)->DeleteLocalRef(env, answer);
    return 1;
}

static XmipStatus validate(void *state, void *contract, const XmipReader *in,
                           const XmipDiagnostic **out, size_t *out_len)
{
    State *s = state;
    Contract *c = contract;
    if (s == NULL || c == NULL || in == NULL || in->read == NULL || out == NULL ||
        out_len == NULL)
    {
        return XMIP_E_INVALID;
    }
    *out = NULL;
    *out_len = 0;
    JNIEnv *env = attached(s);
    if (env == NULL)
    {
        return XMIP_E_STATE;
    }
    uint8_t *bytes = NULL;
    size_t len = 0;
    size_t cap = 0;
    for (;;)
    {
        if (cap - len < 4096)
        {
            size_t grown = cap == 0 ? 8192 : cap * 2;
            uint8_t *bigger = realloc(bytes, grown);
            if (bigger == NULL)
            {
                free(bytes);
                return XMIP_E_CAPACITY;
            }
            bytes = bigger;
            cap = grown;
        }
        int64_t got = in->read(in->ctx, bytes + len, cap - len);
        if (got < 0)
        {
            free(bytes);
            return (XmipStatus)got;
        }
        if (got == 0)
        {
            break;
        }
        len += (size_t)got;
    }
    jbyteArray array = (*env)->NewByteArray(env, (jsize)len);
    if (array == NULL)
    {
        (*env)->ExceptionClear(env);
        free(bytes);
        fail(s, "the JVM is out of memory");
        return XMIP_E_CAPACITY;
    }
    (*env)->SetByteArrayRegion(env, array, 0, (jsize)len, (const jbyte *)bytes);
    free(bytes);
    jstring descriptor = (*env)->NewStringUTF(env, c->descriptor ? c->descriptor : "");
    int answered = call_string(s, env, s->validate_method, descriptor, array, s->message,
                               sizeof s->message);
    (*env)->DeleteLocalRef(env, array);
    (*env)->DeleteLocalRef(env, descriptor);
    if (answered < 0)
    {
        return XMIP_E_INTERNAL;
    }
    if (answered == 0 || s->message[0] == '\0')
    {
        return XMIP_OK;
    }
    s->diagnostic = (XmipDiagnostic){
        .code = XMIP_E_CONTRACT,
        .message = literal(s->message),
        .location = literal(""),
        .offset = UINT64_MAX,
    };
    *out = &s->diagnostic;
    *out_len = 1;
    return XMIP_E_CONTRACT;
}

static XmipStatus implies(void *state, void *contract, XmipStr key, XmipStr *out)
{
    State *s = state;
    Contract *c = contract;
    if (s == NULL || c == NULL || out == NULL)
    {
        return XMIP_E_INVALID;
    }
    JNIEnv *env = attached(s);
    if (env == NULL)
    {
        return XMIP_E_STATE;
    }
    char key_text[256];
    snprintf(key_text, sizeof key_text, "%.*s", (int)(key.len < 255 ? key.len : 255),
             (const char *)key.ptr);
    jstring descriptor = (*env)->NewStringUTF(env, c->descriptor ? c->descriptor : "");
    jstring asked = (*env)->NewStringUTF(env, key_text);
    int answered = call_string(s, env, s->implies_method, descriptor, asked, s->implied,
                               sizeof s->implied);
    (*env)->DeleteLocalRef(env, descriptor);
    (*env)->DeleteLocalRef(env, asked);
    if (answered < 0)
    {
        return XMIP_E_INTERNAL;
    }
    if (answered == 0)
    {
        return XMIP_E_NOT_FOUND;
    }
    *out = literal(s->implied);
    return XMIP_OK;
}

static XmipStr last_error(void *state)
{
    State *s = state;
    return literal(s->error);
}

/* The JVM outlives the module: JNI forbids restarting one in a process. */
static void destroy(void *state)
{
    free(state);
}

static const XmipContractVtable VTABLE = {
    .header =
        {
            .trait_major = 1u,
            .trait_minor = 0u,
            .configure = configure,
            .start = start,
            .stop = stop,
        },
    .load = load,
    .release = release,
    .validate = validate,
    .implies = implies,
};

XMIP_EXPORT XmipStatus xmip_create_module_v1(const XmipHost *host, XmipModule *out)
{
    if (host == NULL || out == NULL)
    {
        return XMIP_E_INVALID;
    }
    if (host->abi_version != XMIP_ABI_VERSION)
    {
        return XMIP_E_UNSUPPORTED;
    }
    State *state = calloc(1, sizeof *state);
    if (state == NULL)
    {
        return XMIP_E_CAPACITY;
    }
    *out = (XmipModule){
        .descriptor =
            {
                .abi_version = XMIP_ABI_VERSION,
                .provider = literal("core"),
                .module = literal("contract"),
                .standard = literal("java"),
                .trait_major = 1u,
                .trait_minor = 0u,
                .module_major = 0u,
                .module_minor = 1u,
                .module_patch = 0u,
            },
        .state = state,
        .vtable = &VTABLE,
        .last_error = last_error,
        .destroy = destroy,
    };
    return XMIP_OK;
}
