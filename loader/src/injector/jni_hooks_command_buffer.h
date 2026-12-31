#ifndef JNI_HOOKS_COMMAND_BUFFER_H
#define JNI_HOOKS_COMMAND_BUFFER_H

/*
 * ZygoteCommandBuffer argument scrub.
 *
 * nativeNextArg() is the only point that sees the complete wire-format argument lines
 * ("--package-name=...", "--nice-name=...", "--app-data-dir=...", ...), so the hooks are:
 *   nativeNextArg        stash each line
 *   nativeForkRepeatedly mark the command as a fork command
 *   nativeGetCount       finish the previous command, before ZygoteHooks.preFork()
 *   freeNativeBuffer     finish the command after postForkCommon()
 *
 * The scrub runs from the last two because the zygote's pre-fork/post-fork critical region
 * sits between them, and JNI string writes are not safe there.  Children keep their own COW
 * copy, which handleChildProc()/zygoteInit() still use.
 */
static jstring (*zygote_args_next_arg_orig)(JNIEnv *, jclass, jlong) = NULL;
static jboolean (*zygote_args_fork_repeatedly_orig)(JNIEnv *, jclass, jlong, jint, jint, jint, jstring) = NULL;
static jint (*zygote_args_get_count_orig)(JNIEnv *, jclass, jlong) = NULL;
static void (*zygote_args_free_buffer_orig)(JNIEnv *, jclass, jlong) = NULL;

/* Stash the argument the zygote just parsed, then return it unchanged. */
static jstring zygote_args_next_arg(JNIEnv *env, jclass clazz, jlong buffer) {
  jstring arg = zygote_args_next_arg_orig(env, clazz, buffer);

  rz_zygote_args_stash(env, arg);

  return arg;
}

/*
 * The native fork loop may fork several children from one command.  Mark the command, and in
 * the child drop the inherited references: the child still uses its own copy of the parsed
 * values.  The parent keeps the stash for nativeGetCount()/freeNativeBuffer() to scrub.
 */
static jboolean zygote_args_fork_repeatedly(JNIEnv *env, jclass clazz, jlong buffer,
                                            jint zygote_socket_fd, jint expected_uid,
                                            jint min_uid, jstring first_nice_name) {
  rz_zygote_args_begin_fork();

  jboolean in_child = zygote_args_fork_repeatedly_orig(
    env, clazz, buffer, zygote_socket_fd, expected_uid, min_uid, first_nice_name
  );

  if (in_child) {
    rz_zygote_args_set_child(true);
    rz_zygote_args_clear(env);
  } else {
    rz_zygote_args_set_child(false);
  }

  return in_child;
}

/*
 * ZygoteConnection calls getCount() at the start of the next command.  By then the previous
 * command is fully handled and the zygote is outside its fork critical region, which is the
 * safe point to scrub.
 */
static jint zygote_args_get_count(JNIEnv *env, jclass clazz, jlong buffer) {
  rz_zygote_args_finish_command(env);

  return zygote_args_get_count_orig(env, clazz, buffer);
}

/*
 * The buffer is closed after the command has run, so this is the second safe point.
 * finish_command() only scrubs commands marked as fork commands: --set-api-denylist-exemptions
 * is read after close, so its strings must stay intact.
 */
static void zygote_args_free_buffer(JNIEnv *env, jclass clazz, jlong buffer) {
  zygote_args_free_buffer_orig(env, clazz, buffer);

  rz_zygote_args_finish_command(env);
}

/* Install the hooks once; initialize_jni_hook() can run more than once per process. */
static void do_hook_command_buffer(JNIEnv *env) {
  static bool hooks_done = false;

  if (!can_hook_jni || hooks_done) return;

  hooks_done = true;

  const char *clz = "com/android/internal/os/ZygoteCommandBuffer";

  JNINativeMethod candidates[] = {
    {
      "nativeNextArg",
      "(J)Ljava/lang/String;",
      (void *) &zygote_args_next_arg
    },
    {
      "nativeForkRepeatedly",
      "(JIIILjava/lang/String;)Z",
      (void *) &zygote_args_fork_repeatedly
    },
    {
      "nativeGetCount",
      "(J)I",
      (void *) &zygote_args_get_count
    },
    {
      "freeNativeBuffer",
      "(J)V",
      (void *) &zygote_args_free_buffer
    },
  };

  hook_jni_methods(env, clz, candidates, 4);

  /* hook_jni_methods() replaces fnPtr with the original entry point (or NULL), and it has
     already stashed the ART page for the cleanup path. */
  if (candidates[0].fnPtr) {
    zygote_args_next_arg_orig = (jstring (*)(JNIEnv *, jclass, jlong)) candidates[0].fnPtr;
  } else {
    LOGW("Zygote arg scrub: nativeNextArg is unavailable");
  }

  if (candidates[1].fnPtr) {
    zygote_args_fork_repeatedly_orig =
      (jboolean (*)(JNIEnv *, jclass, jlong, jint, jint, jint, jstring)) candidates[1].fnPtr;
  } else {
    LOGW("Zygote arg scrub: nativeForkRepeatedly is unavailable");
  }

  if (candidates[2].fnPtr) {
    zygote_args_get_count_orig = (jint (*)(JNIEnv *, jclass, jlong)) candidates[2].fnPtr;
  } else {
    LOGW("Zygote arg scrub: nativeGetCount is unavailable");
  }

  if (candidates[3].fnPtr) {
    zygote_args_free_buffer_orig = (void (*)(JNIEnv *, jclass, jlong)) candidates[3].fnPtr;
  }

  LOGI("Zygote arg scrub: hooks nextArg=%s forkRepeatedly=%s getCount=%s freeBuffer=%s",
       candidates[0].fnPtr ? "on" : "off",
       candidates[1].fnPtr ? "on" : "off",
       candidates[2].fnPtr ? "on" : "off",
       candidates[3].fnPtr ? "on" : "off");
}

#endif /* JNI_HOOKS_COMMAND_BUFFER_H */
