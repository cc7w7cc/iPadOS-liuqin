/*
 * libliuqinsetup: make SpringBoard treat the device as activated and refuse the
 * first-boot setup assistant.  Same two hooks as HackiOS' inject_sb.c (MIT),
 * without its iOS 16.5 address checks: on this 16.6.1 root the classes are
 * looked up and the methods replaced by name.
 *
 *   -[SBLockdownManager _setupActivationState] keeps the answer in an int at +8:
 *   2 = activated, 1 = not, 3 = unknown.  With no answer SpringBoard shows the
 *   setup ("hello") instead of the lock screen.
 *   -[SBSetupManager _setSetupRequiredReason:] with 0 means no setup assistant.
 *
 * The library is inserted into SpringBoard by /usr/libexec/liuqin-springboard.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
#include <spawn.h>

/* stderr goes wherever launchd points it (usually /dev/null), so every line
 * also lands in this file - it is the only way to see whether the patches
 * ran at all. */
#define LIUQIN_LOG "/private/var/tmp/liuqin-setup.log"

static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof line, format, ap);
	va_end(ap);
	if (n > (int)sizeof line - 1) {
		n = (int)sizeof line - 1;
	}
	write(2, line, (size_t)n);
	int fd = open(LIUQIN_LOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (fd >= 0) {
		(void)write(fd, line, (size_t)n);
		(void)close(fd);
	}
}

/* Dump every instance method of a class into the log: the next patch round
 * needs the real selector names on this exact root. */
static void
dump_methods(const char *class_name)
{
	Class cls = objc_getClass(class_name);

	if (cls == Nil) {
		say("liuqin setup: class %s: NOT FOUND\n", class_name);
		return;
	}
	unsigned int count = 0;
	Method *methods = class_copyMethodList(cls, &count);

	say("liuqin setup: class %s: %u instance methods\n", class_name, count);
	for (unsigned int i = 0; i < count; i++) {
		SEL sel = method_getName(methods[i]);

		say("liuqin setup:   %s %s\n", class_name, sel_getName(sel));
	}
	if (methods != NULL) {
		free(methods);
	}
}

#define LOCKDOWN_STATE(manager) (*(int *)((char *)(manager) + 8))
#define LOCKDOWN_ACTIVATED 2

static void
setup_activation_state(id self, __unused SEL selector)
{
	LOCKDOWN_STATE(self) = LOCKDOWN_ACTIVATED;
	say("liuqin setup: activation state -> 2 (activated)\n");
}

static void (*original_set_setup_required_reason)(id, SEL, long);

static void
set_setup_required_reason(id self, SEL selector, long reason)
{
	if (reason != 0) {
		say("liuqin setup: setup reason %ld -> 0\n", reason);
	}
	if (original_set_setup_required_reason != NULL) {
		original_set_setup_required_reason(self, selector, 0);
	}
}

static int patched_activation, patched_reason, dumped_setup;

static void
patch_classes(void)
{
	if (!patched_activation) {
		Class lock = objc_getClass("SBLockdownManager");
		Method activation = lock != Nil ? class_getInstanceMethod(lock, sel_registerName("_setupActivationState")) : NULL;

		if (activation != NULL) {
			method_setImplementation(activation, (IMP)setup_activation_state);
			patched_activation = 1;
			say("liuqin setup: SBLockdownManager activation patched\n");
		} else {
			say("liuqin setup: SBLockdownManager %s, method %s\n",
			    lock != Nil ? "found" : "NOT FOUND",
			    activation != NULL ? "found" : "NOT FOUND");
		}
	}
	if (!patched_reason) {
		Class setup = objc_getClass("SBSetupManager");
		Method reason = setup != Nil ? class_getInstanceMethod(setup, sel_registerName("_setSetupRequiredReason:")) : NULL;

		if (reason != NULL) {
			original_set_setup_required_reason = (void (*)(id, SEL, long))method_getImplementation(reason);
			method_setImplementation(reason, (IMP)set_setup_required_reason);
			patched_reason = 1;
			say("liuqin setup: SBSetupManager reason patched\n");
		} else {
			say("liuqin setup: SBSetupManager %s, method %s\n",
			    setup != Nil ? "found" : "NOT FOUND",
			    reason != NULL ? "found" : "NOT FOUND");
		}
	}
}

static void
image_added(const struct mach_header *header __unused, intptr_t slide __unused)
{
	patch_classes();
}

/*
 * launchd loads a prebuilt cache and never rescans LaunchDaemons, so the
 * liuqin-shell job is never read.  Spawn it straight from here instead: this
 * library is loaded into SpringBoard once per boot, so the shell (a detached
 * loop of connect/sleep) starts on its own.  The sandbox on this port is a
 * permissive stand-in, so the child is not network-blocked.
 */
static void
spawn_shell(void)
{
	extern char **environ;
	pid_t pid = -1;
	char *argv[] = { "/liuqin-shell", NULL };
	int rc = posix_spawn(&pid, "/liuqin-shell", NULL, NULL, argv, environ);

	if (rc != 0) {
		say("liuqin setup: posix_spawn /liuqin-shell failed (%d)\n", rc);
	} else {
		say("liuqin setup: spawned shell pid %d\n", (int)pid);
	}
}

__attribute__((constructor)) static void
liuqin_setup_init(void)
{
	say("liuqin setup: loaded into %s (pid %d)\n", getprogname(), getpid());
	/* The root shell is now spawned from libliuqintouch inside backboardd
	 * (uid 0); spawning another from SpringBoard would just fight the same
	 * port with a mobile-uid shell. */
	patch_classes();
	_dyld_register_func_for_add_image(image_added);
	say("liuqin setup: activation %s, setup reason %s\n",
	    patched_activation ? "patched" : "not yet", patched_reason ? "patched" : "not yet");
	/* One-shot method inventory of the Setup assistant, for the next patch
	 * round.  Runs in whatever process we are in; in SpringBoard the classes
	 * are simply absent and the log says so. */
	if (!dumped_setup) {
		dumped_setup = 1;
		dump_methods("SetupController");
		dump_methods("ActivationController");
		dump_methods("SBSetupManager");
	}
}
