#include <jni.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "logging.h"

#include "zygote_args.h"

/* A fork command carries a few dozen arguments; 256 is comfortably above any of them. */
#define ZYGOTE_ARGS_MAX 256

/*
 * Why the scrub is temporary-count based and not a raw heap write
 *
 * ART stores a String's characters inline in the object (mirror::String::value_), not in a
 * Java array.  The dex class only exposes the packed "count" field:
 *   length     = count >> 1
 *   compressed = count & 1        (StringCompressionFlag::kCompressed == 0)
 * and ART's HPROF writer emits the inline bytes as a synthetic primitive array.
 *
 * Setting count to 0 is wrong: the heap walker computes String::SizeOf() from count, so a
 * shorter count makes it advance only part of the object, land inside the inline value and
 * treat arbitrary bytes as a class pointer.  That crashes HPROF (tombstone evidence).
 *
 * Reading or writing the inline value through ART's object pointer requires the mutator
 * lock and moving-GC protection, which an injected NDK library cannot obtain safely
 * across Android 12-17.  GetStringCritical() is the JNI entry that does provide that:
 * it disables moving GC / thread flip and returns the inline pointer -- but only for an
 * *uncompressed* String.  For compressed strings it copies.
 *
 * So a compressed String is briefly re-tagged as uncompressed with:
 *   fake_length = ceil(length / 2)
 *   fake_count  = (fake_length << 1) | kUncompressed
 * String::SizeOf() then reports RoundUp(16 + 2 * fake_length, 8), which equals the
 * original RoundUp(16 + length, 8) for every length, so the object size and the HPROF
 * record shape stay valid even during the window.  GetStringCritical() then returns the
 * inline pointer, the bytes are zeroed, ReleaseStringCritical() drops the GC guard (while
 * the count is still uncompressed, so it can decrement), and only then is the original
 * count restored.
 *
 * If the runtime still returns a copy (is_copy != JNI_FALSE), the string is left intact,
 * the copy is released, the count is restored, and the scrub disables itself instead of
 * guessing.
 */

static jfieldID string_count_field = NULL;
static bool compact_strings = false;
static bool scrub_ready = false;
static bool init_attempted = false;
static bool stash_overflow_logged = false;
static bool stash_logged_once = false;
static bool zero_logged_once = false;
static bool summary_logged_once = false;
static bool copy_logged_once = false;
static bool diag_logged = false;
static unsigned scrub_events = 0;
static unsigned zeroed_strings = 0;

/*
 * The stash is per thread because command parsing is, and because a zygote forks with
 * whatever the parsing thread holds.  Each entry is a global reference so the String stays
 * reachable (and cannot be collected) until the command is finished.
 *
 * It is deliberately NOT a `__thread` variable.  The NDK compiles thread locals with
 * emulated TLS, which registers a pthread key whose destructor is compiler-rt code inside
 * this library.  This library is unmapped after specialization, so that key would outlive
 * the code it points at: a dangling destructor in Bionic's key table (reportable by
 * runtime probes and a crash for any thread that exits afterwards).  A pthread key with a
 * NULL destructor gives the same per-thread isolation and stays inert once we are gone.
 */
struct zygote_args_state {
  jstring args[ZYGOTE_ARGS_MAX];
  int count;
  bool is_child;
  bool fork_command;
};

static pthread_key_t zygote_args_key;
static pthread_once_t zygote_args_key_once = PTHREAD_ONCE_INIT;
static bool zygote_args_key_ready = false;
/* Used only if the key cannot be created, so the hooks keep working on one shared state. */
static struct zygote_args_state zygote_args_fallback;

static void zygote_args_create_key(void) {
  zygote_args_key_ready = pthread_key_create(&zygote_args_key, NULL) == 0;
}

static struct zygote_args_state *zygote_args_state(void) {
  pthread_once(&zygote_args_key_once, zygote_args_create_key);

  if (!zygote_args_key_ready) return &zygote_args_fallback;

  struct zygote_args_state *state = (struct zygote_args_state *)pthread_getspecific(zygote_args_key);
  if (state) return state;

  state = (struct zygote_args_state *)calloc(1, sizeof(struct zygote_args_state));
  if (!state) return &zygote_args_fallback;

  if (pthread_setspecific(zygote_args_key, state) != 0) {
    free(state);

    return &zygote_args_fallback;
  }

  return state;
}

static void zygote_args_release_state(void) {
  if (!zygote_args_key_ready) return;

  struct zygote_args_state *state =
    (struct zygote_args_state *)pthread_getspecific(zygote_args_key);

  if (state) {
    pthread_setspecific(zygote_args_key, NULL);
    free(state);
  }
}

void rz_zygote_args_begin_fork(void) { zygote_args_state()->fork_command = true; }

void rz_zygote_args_set_child(bool child) { zygote_args_state()->is_child = child; }

void rz_zygote_args_finish_command(JNIEnv *env) {
  if (!env) return;

  struct zygote_args_state *state = zygote_args_state();

  if (!state->is_child && state->fork_command) {
    rz_zygote_args_scrub(env);
  } else {
    /* Child, or a non-fork command whose values are still read after the buffer closes. */
    rz_zygote_args_clear(env);
  }

  state->fork_command = false;
  zygote_args_release_state();
}

void rz_zygote_args_uninit(void) {
  if (!zygote_args_key_ready) return;

  struct zygote_args_state *state =
    (struct zygote_args_state *)pthread_getspecific(zygote_args_key);

  if (state) {
    pthread_setspecific(zygote_args_key, NULL);
    free(state);
  }

  if (pthread_key_delete(zygote_args_key) == 0) {
    zygote_args_key_ready = false;
    /* Re-arm the once control with the key: a process that keeps running (the unmap can
       be aborted after this point) would otherwise fall back to the shared state forever,
       because pthread_once() never calls the creator again. */
    zygote_args_key_once = PTHREAD_ONCE_INIT;
  }
}

/*
 * Resolve what the scrub needs: the packed count field and whether strings are compressed.
 * Anything missing disables the scrub rather than risking a guess.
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

  /* Publish the layout only after every prerequisite resolved.  Until then the scrub and
     the stash stay disabled, so a failed init cannot leave state that looks usable. */
  string_count_field = count_field;
  scrub_ready = true;

  LOGI("Zygote arg scrub active (temporary count, compact=%s)", compact_strings ? "on" : "off");
}

/*
 * Zero one argument's inline value.
 *
 * The @p arg is a stashed global reference.  The sequence is:
 *   1. read count and the runtime length; reject empty or inconsistent strings;
 *   2. for a compressed string, re-tag it as uncompressed with a length whose SizeOf()
 *      matches the original object size;
 *   3. GetStringCritical() to pin the inline value and disable moving GC;
 *   4. zero it, release the critical section, restore the original count;
 *   5. if the runtime returned a copy anyway, disable the scrub (no write happened).
 */
void rz_zygote_args_scrub_string(JNIEnv *env, jstring arg) {
  if (!env || !arg || !scrub_ready || !string_count_field) return;

  jint original_count = (*env)->GetIntField(env, arg, string_count_field);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);

    return;
  }

  const bool originally_compressed = compact_strings && ((original_count & 1u) == 0);
  /* With COMPACT_STRINGS the count is always packed (length << 1 | flag), so shift
     regardless of the flag; without compression it is the length. */
  const jint length =
    compact_strings ? (jint)((uint32_t)original_count >> 1) : original_count;

  if (!diag_logged) {
    diag_logged = true;
    LOGI("Zygote arg scrub diag: count=%d compact=%d compressed=%d length=%d",
         original_count, compact_strings, originally_compressed, length);
  }

  if (length <= 0) return;

  /* Refuse to write if the packed count disagrees with the runtime's own length; a layout
     change must disable the scrub, not turn into an overrun. */
  jint java_length = (*env)->GetStringLength(env, arg);
  if ((*env)->ExceptionCheck(env) || java_length != length) {
    (*env)->ExceptionClear(env);

    return;
  }

  jboolean is_copy = JNI_TRUE;
  const jchar *chars = NULL;
  size_t bytes = 0;

  if (originally_compressed) {
    /* Re-tag as uncompressed with ceil(length / 2) UTF-16 units.  The object size reported
       by String::SizeOf() is unchanged (the +1 for an odd length is swallowed by the
       8-byte alignment), so a concurrent heap walk sees the same bounds. */
    const jint fake_length = (jint)(((uint32_t)length + 1u) >> 1);
    const jint fake_count = (jint)(((uint32_t)fake_length << 1) | 1u);

    (*env)->SetIntField(env, arg, string_count_field, fake_count);
    if ((*env)->ExceptionCheck(env)) {
      (*env)->ExceptionClear(env);

      return;
    }

    bytes = (size_t)fake_length * sizeof(jchar);
    chars = (*env)->GetStringCritical(env, arg, &is_copy);
    if (chars) {
      if (is_copy == JNI_FALSE) memset((void *)chars, 0, bytes);

      /* Release while the count is still uncompressed: ReleaseStringCritical re-reads
         IsCompressed() to decide whether to drop the moving-GC guard, and it would also
         delete[] the inline pointer if the count were already back to compressed. */
      (*env)->ReleaseStringCritical(env, arg, chars);
    }

    (*env)->SetIntField(env, arg, string_count_field, original_count);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  } else {
    bytes = (size_t)length * sizeof(jchar);
    chars = (*env)->GetStringCritical(env, arg, &is_copy);
    if (chars) {
      if (is_copy == JNI_FALSE) memset((void *)chars, 0, bytes);

      (*env)->ReleaseStringCritical(env, arg, chars);
    }
  }

  if (!chars) return;

  if (is_copy == JNI_FALSE) {
    zeroed_strings++;

    if (!zero_logged_once) {
      zero_logged_once = true;
      LOGI("Zygote arg scrub: zeroed first argument in place (count=%d, bytes=%zu, pid=%d)",
           original_count, bytes, (int)getpid());
    }

    return;
  }

  /* The runtime gave us a copy: the inline bytes were not touched and the string is intact
     (the count is restored above).  Stop stashing for the rest of the process. */
  scrub_ready = false;

  if (!copy_logged_once) {
    copy_logged_once = true;
    LOGW("Zygote arg scrub: GetStringCritical returned a copy, scrub disabled");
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
  if (!env || !arg || !scrub_ready) return;

  struct zygote_args_state *state = zygote_args_state();

  /* A forked child keeps its own private copy of the arguments; it never scrubs. */
  if (state->is_child) return;

  if (state->count >= ZYGOTE_ARGS_MAX) {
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

  state->args[state->count++] = global;
}

/*
 * Zero the stashed arguments and drop the references.
 *
 * Parent zygote only (see rz_zygote_args_finish_command()).  The summary line is written on
 * the first scrub and then sparsely, so a normal boot does not produce one line per app.
 */
void rz_zygote_args_scrub(JNIEnv *env) {
  if (!env) return;

  struct zygote_args_state *state = zygote_args_state();
  const int count = state->count;

  if (count > 0 && string_count_field) {
    for (int i = 0; i < count; i++) {
      rz_zygote_args_scrub_string(env, state->args[i]);
      (*env)->DeleteGlobalRef(env, state->args[i]);
      state->args[i] = NULL;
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
      (*env)->DeleteGlobalRef(env, state->args[i]);
      state->args[i] = NULL;
    }
  }

  state->count = 0;
}

/* Drop the stashed references without touching the strings; used in children and on close. */
void rz_zygote_args_clear(JNIEnv *env) {
  if (!env) return;

  struct zygote_args_state *state = zygote_args_state();

  for (int i = 0; i < state->count; i++) {
    (*env)->DeleteGlobalRef(env, state->args[i]);
    state->args[i] = NULL;
  }

  state->count = 0;
}
