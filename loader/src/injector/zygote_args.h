#ifndef ZYGOTE_ARGS_H
#define ZYGOTE_ARGS_H

#include <jni.h>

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
 * Resolve the ART entry points and the String layout once per process.  Safe to call from
 * every zygote: a second call is a no-op.  The scrub stays disabled (and logs a warning)
 * when the layout or symbols cannot be resolved; it never guesses.
 */
void rz_zygote_args_init(JNIEnv *env);

/*
 * Stash one complete argument returned by ZygoteCommandBuffer.nativeNextArg().
 *
 * The string is kept as a JNI global reference so it stays reachable until the command is
 * finished.  The stash is thread-local and bounded by ZYGOTE_ARGS_MAX; overflow is logged
 * once and later arguments are simply not stashed.
 */
void rz_zygote_args_stash(JNIEnv *env, jstring arg);

/* Mark the command currently being parsed as a fork command, so it is scrubbed later. */
void rz_zygote_args_begin_fork(void);

/*
 * Record whether the current process is a forked child (app, USAP, system_server) rather than
 * a zygote server.  A child must never scrub the shared strings: it still reads
 * mRemainingArgs() and the parsed values after the fork, and its COW copy is private anyway.
 * An AppZygote child is itself a zygote server and is therefore recorded as not-a-child.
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
 * Zero the stashed argument values and drop the references.
 *
 * Only the parent zygote calls this.  It resolves each String object and blanks its inline
 * value bytes while leaving the object's count and size intact (see zygote_args.c for why
 * changing the count corrupts ART's HPROF heap walk).
 */
void rz_zygote_args_scrub(JNIEnv *env);

/* Drop the stashed references without touching the strings.  Safe in children. */
void rz_zygote_args_clear(JNIEnv *env);

/*
 * Blank one String's inline value bytes in place.
 *
 * This does not change String.count, so the object keeps its size and HPROF record shape.
 * It is a no-op when the String layout was not resolved or the argument is empty.
 */
void rz_zygote_args_scrub_string(JNIEnv *env, jstring arg);

/* Blank every String in an array (parsed values such as the pkg-data-info lists). */
void rz_zygote_args_scrub_string_array(JNIEnv *env, jobjectArray array);

#ifdef __cplusplus
}
#endif

#endif /* ZYGOTE_ARGS_H */
