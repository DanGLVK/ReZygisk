#ifndef ZYGOTE_ARGS_H
#define ZYGOTE_ARGS_H

#include <jni.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Zygote argument residue scrub.
 *
 * ZygoteConnection parses every process-start command into java.lang.String objects in the
 * platform zygote.  The strings are garbage once the command has been handled, but the zygote
 * rarely collects them and every later fork inherits them through COW.  A fresh app (or an
 * isolated process bound by an ordinary app) can therefore read the complete startup arguments
 * of processes it has nothing to do with through its own heap.
 *
 * nativeNextArg() is the only place that sees the complete wire-format lines.  Stash each one,
 * and zero the parent zygote's copies once the fork command has been handled.  Children keep
 * their own COW copy, which they still need.
 */

/* Resolve java.lang.String.value and prepare the scrub.  Safe to call once per process. */
void rz_zygote_args_init(JNIEnv *env);

/* Remember a full argument returned by ZygoteCommandBuffer.nativeNextArg(). */
void rz_zygote_args_stash(JNIEnv *env, jstring arg);

/* Mark the current command as a fork command whose arguments must be scrubbed later. */
void rz_zygote_args_begin_fork(void);

/* Record whether this process is a forked child (app/USAP) rather than a zygote server. */
void rz_zygote_args_set_child(bool child);

/*
 * Finish the current command.  In a zygote server (including an AppZygote server), scrub
 * the previous fork command's arguments; in a forked child, only drop the references.
 * Must be called from a normal runtime state (before preFork / after postForkCommon), never
 * from inside the zygote's pre-fork or post-fork critical region.
 */
void rz_zygote_args_finish_command(JNIEnv *env);

/* Zero every stashed argument and drop the references.  Parent zygote only. */
void rz_zygote_args_scrub(JNIEnv *env);

/* Drop the stashed references without touching the strings.  Safe in children. */
void rz_zygote_args_clear(JNIEnv *env);

/* Zero one String's backing array, if the runtime layout is supported. */
void rz_zygote_args_scrub_string(JNIEnv *env, jstring arg);

/* Zero every String in an array (parsed values such as pkg-data-info lists). */
void rz_zygote_args_scrub_string_array(JNIEnv *env, jobjectArray array);

#ifdef __cplusplus
}
#endif

#endif /* ZYGOTE_ARGS_H */
