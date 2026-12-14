#ifndef ZYGOTE_ARGS_H
#define ZYGOTE_ARGS_H

#include <jni.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Zygote argument residue scrub.
 *
 * The platform zygote parses every process-start command in Java.  Each argument line becomes
 * a java.lang.String in the zygote's heap: "--package-name=...", "--nice-name=...",
 * "--app-data-dir=...", "--seinfo=...", "--invoke-with", ...  Once the command has been
 * handled the strings are garbage, but the zygote rarely collects them, and every later child
 * inherits the zygote's Java heap through copy-on-write.  A freshly bound isolated process, or
 * any app that can take a heap dump, can therefore read the launch arguments of processes it
 * never launched.
 *
 * This is stock platform behaviour, not something a root framework creates.  We clean it in
 * the zygote because that is the one place where the fix applies to every later child.
 *
 * nativeNextArg() is the only point that sees the complete wire-format lines, so each one is
 * stashed there.  The actual scrub runs from nativeGetCount()/freeNativeBuffer(), which run
 * outside the zygote's pre-fork/post-fork critical region.  Children keep their own COW copy,
 * which handleChildProc()/zygoteInit() still use.
 */

/*
 * Resolve the String layout once per process.  Safe to call from every zygote: a second call
 * is a no-op.  The scrub stays disabled (and logs a warning) when the layout cannot be
 * resolved; it never guesses.
 */
void rz_zygote_args_init(JNIEnv *env);

/*
 * Stash one complete argument returned by ZygoteCommandBuffer.nativeNextArg().
 *
 * The string is kept as a JNI global reference so it stays reachable until the command is
 * finished.  The stash is per thread and bounded by ZYGOTE_ARGS_MAX; overflow is logged
 * once and later arguments are simply not stashed.  It rides a pthread key with a NULL
 * destructor rather than `__thread`, so nothing in it points into this library after it is
 * unmapped (see zygote_args.c).
 */
void rz_zygote_args_stash(JNIEnv *env, jstring arg);

/* Mark the command currently being parsed as a fork command, so it is scrubbed later. */
void rz_zygote_args_begin_fork(void);

/*
 * Record whether the current process is a forked child (app, USAP, system_server) rather than
 * the platform zygote.  A child must never scrub the shared strings: it still reads
 * mRemainingArgs() and the parsed values after the fork, and its COW copy is private anyway.
 * An AppZygote child is unhooked and unmapped by the loader like any other child, so it is
 * treated as a child too and does not scrub its own children.
 */
void rz_zygote_args_set_child(bool child);

/*
 * Finish the command that was just handled.
 *
 * In a zygote server with a pending fork command, zero the stashed argument values.  In a
 * forked child, or for commands that are not fork commands (--preload-app,
 * --set-api-denylist-exemptions), only drop the references: those values are still used
 * after the command buffer closes.
 *
 * Call this only from a normal runtime state: the start of nativeGetCount() (before
 * ZygoteHooks.preFork()) or the end of freeNativeBuffer() (after postForkCommon()).  Never
 * from inside the pre-fork/post-fork critical region.
 */
void rz_zygote_args_finish_command(JNIEnv *env);

/*
 * Remove the pthread key and release the current thread's stash before the library is
 * unmapped.  Call this only during process cleanup after all argument references are clear.
 * The key has a NULL destructor, so it remains inert but is also deleted explicitly.
 */
void rz_zygote_args_uninit(void);

/*
 * Zero the stashed argument values and drop the references.
 *
 * Only the parent zygote calls this.  The write goes through GetStringCritical(), which
 * enters the ART runtime, disables moving GC/thread flip and pins the inline value, so the
 * bytes cannot move underneath the write and no ART object pointer is handled by hand.  A
 * compressed String is briefly re-tagged as uncompressed with a length whose object size is
 * identical, because GetStringCritical() only hands out the inline pointer for an
 * uncompressed String; the original count is restored before the call returns.
 */
void rz_zygote_args_scrub(JNIEnv *env);

/* Drop the stashed references without touching the strings.  Safe in children. */
void rz_zygote_args_clear(JNIEnv *env);

/*
 * Blank one String's inline value bytes in place.
 *
 * The String's object size is never changed, so its HPROF record keeps its shape.  It is a
 * no-op when the String layout was not resolved, the argument is empty, or the runtime
 * refuses to hand out the inline value.
 */
void rz_zygote_args_scrub_string(JNIEnv *env, jstring arg);

#ifdef __cplusplus
}
#endif

#endif /* ZYGOTE_ARGS_H */
