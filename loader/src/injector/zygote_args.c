#include <dlfcn.h>
#include <jni.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include "logging.h"
#include "plti.h"

#include "zygote_args.h"

/* A fork command carries a few dozen arguments; 256 is comfortably above any of them. */
#define ZYGOTE_ARGS_MAX 256

/*
 * Why the inline value and not the count
 *
 * ART stores a String's characters inline in the object (mirror::String::value_), not in a
 * Java array.  The dex class only exposes the packed "count" field:
 *   length     = count >> 1
 *   compressed = count & 1        (when COMPACT_STRINGS is enabled)
 * and ART's HPROF writer emits the inline bytes as a synthetic primitive array.
 *
 * The obvious cleanup, setting count to 0, is wrong: the heap walker computes
 * String::SizeOf() from count, so a shorter count makes it advance only part of the
 * object, land inside the inline value and treat arbitrary bytes as a class pointer.
 * That crashes HPROF (and with it any heap dump, including an isolated service's).
 *
 * So count stays untouched and only the value bytes are zeroed.  The object keeps its
 * original size, the HPROF record keeps its original shape, and the scanner simply sees an
 * all-NUL value array.
 *
 * Object layout (mirror::Object is 8 bytes on both 32-bit and 64-bit):
 *   offset 0    Object header (8)
 *   offset 8    count (4)
 *   offset 12   hash (4)
 *   offset 16   inline value
 * The offset is fixed by mirror::String's field order, which is audited for Android 12-17.
 *
 * If the ART symbols are unavailable the scrub stays disabled; it never falls back to
 * changing the count.
 */
#define STRING_VALUE_OFFSET 16

typedef void *(*thread_current_fn)(void);
typedef void *(*thread_decode_global_fn)(const void *, jobject);

static thread_current_fn art_thread_current = NULL;
static thread_decode_global_fn art_decode_global = NULL;

static struct plti art_plti;
static bool art_plti_attempted = false;
static bool art_plti_ready = false;

/*
 * Resolve art::Thread::CurrentFromGdb() and art::Thread::DecodeGlobalJObject().
 *
 * dlsym(RTLD_DEFAULT) does not see libart.so from the injected loader's lookup scope, so the
 * second attempt goes through PLTI: it parses the already-mapped libart.so from
 * dl_iterate_phdr (no second copy is dlopen'ed) and reads the symbols from its .dynsym.
 */
static void resolve_art_symbols(void) {
  if (!art_thread_current) {
    art_thread_current = (thread_current_fn)dlsym(RTLD_DEFAULT, "_ZN3art6Thread14CurrentFromGdbEv");
  }
  if (!art_decode_global) {
    art_decode_global = (thread_decode_global_fn)dlsym(
      RTLD_DEFAULT, "_ZNK3art6Thread19DecodeGlobalJObjectEP8_jobject");
  }

  if (art_thread_current && art_decode_global) return;

  if (!art_plti_attempted) {
    art_plti_attempted = true;

    plti_init(&art_plti);
    art_plti_ready = plti_add_lib(&art_plti, "libart.so");
    if (!art_plti_ready) {
      LOGW("Zygote arg scrub: plti_add_lib(libart.so) failed");

      plti_deinit(&art_plti);

      return;
    }
  }

  if (!art_plti_ready) {
    plti_deinit(&art_plti);

    return;
  }

  if (!art_thread_current) {
    art_thread_current = (thread_current_fn)plti_find_symbol(
      &art_plti, "libart.so", "_ZN3art6Thread14CurrentFromGdbEv");
  }
  if (!art_decode_global) {
    art_decode_global = (thread_decode_global_fn)plti_find_symbol(
      &art_plti, "libart.so", "_ZNK3art6Thread19DecodeGlobalJObjectEP8_jobject");
  }

  /* The resolved addresses stay valid after the ELF image is freed. */
  plti_deinit(&art_plti);
  art_plti_ready = false;

  if (art_thread_current && art_decode_global) {
    LOGI("Zygote arg scrub: ART object decode symbols resolved from libart.so");
  }
}

static jfieldID string_count_field = NULL;
static bool compact_strings = false;
static bool scrub_ready = false;
static bool init_attempted = false;
static bool stash_overflow_logged = false;
static bool stash_logged_once = false;
static bool zero_logged_once = false;
static bool summary_logged_once = false;
static bool diag_logged = false;
static unsigned scrub_events = 0;
static unsigned zeroed_strings = 0;

/*
 * The stash is per thread because command parsing is, and because a zygote forks with
 * whatever the parsing thread holds.  Each entry is a global reference so the String stays
 * reachable (and cannot be collected) until the command is finished.
 */
static __thread jstring zygote_args[ZYGOTE_ARGS_MAX];
static __thread int zygote_arg_count = 0;
/* Set while we are inside a forked child; see rz_zygote_args_set_child(). */
static __thread bool zygote_args_is_child = false;
/* Set while the command being parsed is a fork command; only those are scrubbed. */
static __thread bool zygote_args_fork_command = false;

void rz_zygote_args_begin_fork(void) { zygote_args_fork_command = true; }

void rz_zygote_args_set_child(bool child) { zygote_args_is_child = child; }

void rz_zygote_args_finish_command(JNIEnv *env) {
  if (!env) return;

  if (!zygote_args_is_child && zygote_args_fork_command) {
    rz_zygote_args_scrub(env);
  } else {
    /* Child, or a non-fork command whose values are still read after the buffer closes. */
    rz_zygote_args_clear(env);
  }

  zygote_args_fork_command = false;
}

/*
 * Resolve what the scrub needs: the packed count field, whether strings are compressed, and
 * the ART entry points.  Anything missing disables the scrub rather than risking a guess.
 */
void rz_zygote_args_init(JNIEnv *env) {
  if (init_attempted) return;
  init_attempted = true;

  if (!env) return;

  jclass string_class = (*env)->FindClass(env, "java/lang/String");
  if (!string_class) {
    (*env)->ExceptionClear(env);
    LOGW("Zygote arg scrub: java.lang.String not found");

    return;
  }

  jfieldID count_field = (*env)->GetFieldID(env, string_class, "count", "I");
  if (!count_field) {
    (*env)->ExceptionClear(env);
    LOGW("Zygote arg scrub: java.lang.String.count is unavailable");

    (*env)->DeleteLocalRef(env, string_class);

    return;
  }

  jfieldID compact_field = (*env)->GetStaticFieldID(env, string_class, "COMPACT_STRINGS", "Z");
  if (!compact_field) {
    (*env)->ExceptionClear(env);

    LOGW("Zygote arg scrub: COMPACT_STRINGS is unavailable, scrub disabled");

    (*env)->DeleteLocalRef(env, string_class);

    return;
  }

  compact_strings = (*env)->GetStaticBooleanField(env, string_class, compact_field) == JNI_TRUE;

  (*env)->DeleteLocalRef(env, string_class);

  resolve_art_symbols();

  if (!art_thread_current || !art_decode_global) {
    LOGW("Zygote arg scrub: ART object decode symbols are unavailable, scrub disabled");

    return;
  }

  /* Publish the layout only after every prerequisite resolved.  Until then the scrub and
     the stash stay disabled, so a failed init cannot leave state that looks usable. */
  string_count_field = count_field;
  scrub_ready = true;

  LOGI("Zygote arg scrub active (inline value, compact=%s)", compact_strings ? "on" : "off");
}

/*
 * Blank one argument's inline value.
 *
 * The argument String must be reachable: callers pass the stashed global references, or
 * elements of a Java array.  The object pointer is obtained through ART and the value bytes
 * are overwritten with NUL; count, hash and object size are left exactly as ART wrote them.
 */
void rz_zygote_args_scrub_string(JNIEnv *env, jstring arg) {
  if (!env || !arg || !scrub_ready || !string_count_field || !art_thread_current ||
      !art_decode_global) {
    return;
  }

  jint count = (*env)->GetIntField(env, arg, string_count_field);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);

    return;
  }

  /* string.h: StringCompressionFlag::kCompressed == 0, kUncompressed == 1;
     IsCompressed(count) is (count & 1u) == 0.  The bit is inverted from what the name
     suggests, so the comparison is explicit. */
  const bool compressed = compact_strings && ((count & 1u) == 0);
  /* With COMPACT_STRINGS the count is always packed (length << 1 | flag), so shift
     regardless of the flag; without compression it is the length. */
  const jint length = compact_strings ? (jint)((uint32_t)count >> 1) : count;

  if (!diag_logged) {
    diag_logged = true;
    LOGI("Zygote arg scrub diag: count=%d compact=%d compressed=%d length=%d",
         count, compact_strings, compressed, length);
  }

  if (length <= 0) return;

  /* Refuse to write if the packed count disagrees with the runtime's own length; a layout
     change must disable the scrub, not turn into an overrun. */
  jint java_length = (*env)->GetStringLength(env, arg);
  if ((*env)->ExceptionCheck(env) || java_length != length) {
    (*env)->ExceptionClear(env);

    return;
  }

  void *thread = art_thread_current();
  if (!thread) return;

  void *object = art_decode_global(thread, arg);
  if (!object) return;

  /* The String data is compressed bytes or UTF-16 units depending on its coder.  The length
     above is exact for this string, so the write stays inside the inline value. */
  const size_t bytes = compressed ? (size_t)length : (size_t)length * sizeof(jchar);

  /* count is intentionally untouched: HPROF's heap walker derives the object size from it,
     and the value array is simply all NUL afterwards. */
  memset((uint8_t *)object + STRING_VALUE_OFFSET, 0, bytes);
  zeroed_strings++;

  if (!zero_logged_once) {
    zero_logged_once = true;
    LOGI("Zygote arg scrub: zeroed first argument in place (count=%d, bytes=%zu, pid=%d)",
         count, bytes, (int)getpid());
  }
}

/*
 * Keep an argument alive until its command is finished.
 *
 * Called from the nativeNextArg() hook, which runs during normal command parsing.  The global
 * reference is what lets the scrub run later, from the parent only, without the String having
 * been collected in between.
 */
void rz_zygote_args_stash(JNIEnv *env, jstring arg) {
  if (!env || !arg) return;

  /* Nothing to scrub, or a forked child (its copy is private and still in use). */
  if (!scrub_ready || zygote_args_is_child) return;

  if (zygote_arg_count >= ZYGOTE_ARGS_MAX) {
    if (!stash_overflow_logged) {
      stash_overflow_logged = true;
      LOGW("Zygote arg scrub: argument stash is full, skipping the rest");
    }

    return;
  }

  jstring global = (jstring)(*env)->NewGlobalRef(env, arg);
  if (!global) {
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);

    return;
  }

  if (!stash_logged_once) {
    stash_logged_once = true;
    LOGI("Zygote arg scrub: nativeNextArg captured its first argument (pid=%d)", (int)getpid());
  }

  zygote_args[zygote_arg_count++] = global;
}

/*
 * Zero the stashed arguments and drop the references.
 *
 * Parent zygote only (see rz_zygote_args_finish_command()).  The summary line is written on
 * the first scrub and then sparsely, so a normal boot does not produce one line per app.
 */
void rz_zygote_args_scrub(JNIEnv *env) {
  if (!env) return;

  const int count = zygote_arg_count;

  if (count > 0 && string_count_field) {
    for (int i = 0; i < count; i++) {
      rz_zygote_args_scrub_string(env, zygote_args[i]);
      (*env)->DeleteGlobalRef(env, zygote_args[i]);
      zygote_args[i] = NULL;
    }

    scrub_events++;

    /* First scrub proves the hook chain runs; a sparse periodic line keeps it verifiable
       without writing one line per app start. */
    if (!summary_logged_once || (scrub_events % 64) == 0) {
      summary_logged_once = true;
      LOGI("Zygote arg scrub: processed %d argument string(s) (scrubs=%u, zeroed=%u, pid=%d)",
           count, scrub_events, zeroed_strings, (int)getpid());
    }
  } else if (count > 0) {
    if (!summary_logged_once) {
      summary_logged_once = true;
      LOGW("Zygote arg scrub: %d argument string(s) left intact (scrub unavailable)", count);
    }

    for (int i = 0; i < count; i++) {
      (*env)->DeleteGlobalRef(env, zygote_args[i]);
      zygote_args[i] = NULL;
    }
  }

  zygote_arg_count = 0;
}

/* Drop the stashed references without touching the strings; used in children and on close. */
void rz_zygote_args_clear(JNIEnv *env) {
  if (!env) return;

  for (int i = 0; i < zygote_arg_count; i++) {
    (*env)->DeleteGlobalRef(env, zygote_args[i]);
    zygote_args[i] = NULL;
  }

  zygote_arg_count = 0;
}
