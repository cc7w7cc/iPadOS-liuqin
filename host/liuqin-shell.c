/*
 * liuqin-shell: -nostdlib arm64 Mach-O reverse shell for bring-up debugging.
 *
 * The flashed root has no shell, ssh, curl or python (/bin holds df and ps),
 * so there is no way to look around a booted iPadOS from outside.  This
 * program connects back to the bring-up host in a loop and serves a tiny
 * command protocol over the socket:
 *
 *   exec <path> [args...]   fork+execve, stdout/stderr wired to the socket
 *   cat <path>              dump a file
 *   ls <dir>                list directory names
 *   quit                    close the connection
 *
 * No libc: every OS interaction is a raw arm64 syscall (svc #0x80).  Built
 * with -nostdlib -static -no_pie so the kernel maps it without dyld and
 * without rebase work; codesign -s - gives it the ad hoc signature the
 * built-in AMFI expects from a rootfs binary.
 */

typedef unsigned long u64;
typedef long s64;
typedef unsigned int u32;
typedef int s32;
typedef unsigned short u16;
typedef unsigned char u8;

#define SYS_exit          1
#define SYS_fork          2
#define SYS_read          3
#define SYS_write         4
#define SYS_open          5
#define SYS_close         6
#define SYS_wait4         7
#define SYS_execve        59
#define SYS_nanosleep     86
#define SYS_dup2          90
#define SYS_socket        97
#define SYS_connect       98
#define SYS_getdirentries 196
#define SYS_getuid        24
#define SYS_getgid        47
#define SYS_geteuid       25
#define SYS_getegid       43
#define SYS_posix_spawn   244
#define SYS___semwait_signal 334

#define AF_INET     2
#define SOCK_STREAM 1
#define O_RDONLY    0
#define O_WRONLY    0x0001
#define O_CREAT     0x0200
#define O_APPEND    0x0008

/* 192.168.7.1:9999, the USB host side (the kernel gives ue0 192.168.7.2/24
 * and no default route, so only this subnet is reachable).  The host forwards
 * the port to the bring-up machine. */
#define HOST_ADDR 0x0107A8C0u	/* htonl(192.168.7.1) = 01 07 A8 C0 */
#define HOST_PORT 0x0F27u	/* htons(9999) = 0F 27 */

struct sockaddr_in {
	u8  sin_len;
	u8  sin_family;
	u16 sin_port;
	u32 sin_addr;
	u8  sin_zero[8];
};

struct timespec {
	s64 tv_sec;
	s64 tv_nsec;
};

/* getdirentries buffer entry.  The kernel builds struct dirent with
 * __DARWIN_64_BIT_INO_T==0 (see cdefs.h: KERNEL forces it off), so it is the
 * 32-bit-inode layout, not the userland 64-bit one:
 *
 *   ino_t d_ino      -> u32   (not u64, and there is no d_seekoff)
 *   u16    d_reclen
 *   u8     d_type
 *   u8     d_namlen   (one byte, not two)
 *   char   d_name[]
 */
struct diren {
	u32 d_ino;
	u16 d_reclen;
	u8  d_type;
	u8  d_namlen;
	char d_name[1];
};

#ifdef __aarch64__
static s64
sys(s64 n, s64 a, s64 b, s64 c, s64 d, s64 e, s64 f)
{
	register s64 x16 __asm__("x16") = n;
	register s64 x0 __asm__("x0") = a;
	register s64 x1 __asm__("x1") = b;
	register s64 x2 __asm__("x2") = c;
	register s64 x3 __asm__("x3") = d;
	register s64 x4 __asm__("x4") = e;
	register s64 x5 __asm__("x5") = f;

	__asm__ volatile("svc #0x80\n"
	    "b.cs 1f\n"
	    "b 2f\n"
	    "1: neg %x0, %x0\n"		/* error: return -errno */
	    "2:"
	    : "+r"(x0)
	    : "r"(x16), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
	    : "memory", "cc");
	return x0;
}
#else
/* Host syntax check only; never runs. */
static s64
sys(s64 n, s64 a, s64 b, s64 c, s64 d, s64 e, s64 f)
{
	(void)n; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
	return -1;
}
#endif

static u32
slen(const char *s)
{
	u32 n = 0;

	while (s[n] != '\0') {
		n++;
	}
	return n;
}

static void
out(s64 fd, const char *s)
{
	sys(SYS_write, fd, (s64)s, slen(s), 0, 0, 0);
}

static void
outn(s64 fd, const char *s, u32 n)
{
	sys(SYS_write, fd, (s64)s, n, 0, 0, 0);
}

static void
out_num(s64 fd, s64 v)
{
	char b[24];
	int i = 0;

	if (v < 0) {
		out(fd, "-");
		v = -v;
	}
	if (v == 0) {
		out(fd, "0");
		return;
	}
	while (v > 0) {
		b[i++] = (char)('0' + (int)(v % 10));
		v /= 10;
	}
	while (i > 0) {
		outn(fd, &b[--i], 1);
	}
}

static void
do_id(s64 fd)
{
	out(fd, "uid=");
	out_num(fd, sys(SYS_getuid, 0, 0, 0, 0, 0, 0));
	out(fd, " gid=");
	out_num(fd, sys(SYS_getgid, 0, 0, 0, 0, 0, 0));
	out(fd, " euid=");
	out_num(fd, sys(SYS_geteuid, 0, 0, 0, 0, 0, 0));
	out(fd, " egid=");
	out_num(fd, sys(SYS_getegid, 0, 0, 0, 0, 0, 0));
	out(fd, "\n");
}

static s64 logfd = -1;

static void
log_open(void)
{
	logfd = sys(SYS_open, (s64)"/private/var/tmp/liuqin-shell.log",
	    O_WRONLY | O_CREAT | O_APPEND, 0644, 0, 0, 0);
}

static void
log_str(const char *s)
{
	if (logfd >= 0) {
		sys(SYS_write, logfd, (s64)s, slen(s), 0, 0, 0);
	}
}

static void
log_num(s64 v)
{
	char b[24];
	int i = 0;

	if (logfd < 0) {
		return;
	}
	if (v < 0) {
		log_str("-");
		v = -v;
	}
	if (v == 0) {
		log_str("0");
		return;
	}
	while (v > 0) {
		b[i++] = (char)('0' + (int)(v % 10));
		v /= 10;
	}
	while (i > 0) {
		sys(SYS_write, logfd, (s64)&b[--i], 1, 0, 0, 0);
	}
}

static void
sleep3(void)
{
	/* nanosleep is not a BSD syscall on this port; __semwait_signal with a
	 * zero cond/mutex sleeps on the timeout fields instead. */
	sys(SYS___semwait_signal, 0, 0, 0, 0, 3, 0);
}

static s64
dial(void)
{
	struct sockaddr_in sa;
	s64 fd = sys(SYS_socket, AF_INET, SOCK_STREAM, 0, 0, 0, 0);
	int i;

	if (fd < 0) {
		log_str("socket failed ");
		log_num(fd);
		log_str("\n");
		return -1;
	}
	sa.sin_len = (u8)sizeof(sa);
	sa.sin_family = AF_INET;
	sa.sin_port = HOST_PORT;
	sa.sin_addr = HOST_ADDR;
	for (i = 0; i < 8; i++) {
		sa.sin_zero[i] = 0;
	}
	{
		s64 rc = sys(SYS_connect, fd, (s64)&sa, sizeof(sa), 0, 0, 0);

		if (rc < 0) {
			log_str("connect failed ");
			log_num(rc);
			log_str("\n");
			sys(SYS_close, fd, 0, 0, 0, 0, 0);
			return -1;
		}
	}
	return fd;
}

/* Read one line (terminated by \n or connection close).  Returns length. */
static u32
readline(s64 fd, char *line, u32 cap)
{
	u32 n = 0;

	for (;;) {
		char c;
		s64 r = sys(SYS_read, fd, (s64)&c, 1, 0, 0, 0);

		if (r <= 0) {
			return n == 0 ? (u32)-1 : n;
		}
		if (c == '\n' || c == '\r') {
			break;
		}
		if (n < cap - 1) {
			line[n++] = c;
		}
	}
	line[n] = '\0';
	return n;
}

static void
do_cat(s64 fd, const char *path)
{
	char buf[1024];
	s64 f = sys(SYS_open, (s64)path, O_RDONLY, 0, 0, 0, 0);

	if (f < 0) {
		out(fd, "cat: open failed\n");
		return;
	}
	for (;;) {
		s64 r = sys(SYS_read, f, (s64)buf, sizeof(buf), 0, 0, 0);

		if (r <= 0) {
			break;
		}
		outn(fd, buf, (u32)r);
	}
	sys(SYS_close, f, 0, 0, 0, 0, 0);
}

static void
do_ls(s64 fd, const char *path)
{
	char dbuf[4096];
	u64 base = 0;
	s64 f = sys(SYS_open, (s64)path, O_RDONLY, 0, 0, 0, 0);

	if (f < 0) {
		out(fd, "ls: open failed\n");
		return;
	}
	for (;;) {
		s64 r = sys(SYS_getdirentries, f, (s64)dbuf, sizeof(dbuf),
		    (s64)&base, 0, 0);
		s64 off = 0;

		if (r <= 0) {
			break;
		}
		while (off < r) {
			struct diren *d = (struct diren *)(dbuf + off);

			if (d->d_reclen == 0) {
				break;
			}
			outn(fd, d->d_name, d->d_namlen);
			out(fd, "\n");
			off += d->d_reclen;
		}
	}
	sys(SYS_close, f, 0, 0, 0, 0, 0);
}

/* This shell is started via LC_UNIXTHREAD (sp=0), so there is no argv/env on
 * the stack for it; every child it execs therefore gets an empty environment,
 * and dyld aborts such a child before it prints anything.  Hand the children
 * the minimum libSystem / CoreFoundation need to come up. */
static char *liuqin_exec_env[] = {
	"PATH=/bin:/sbin:/usr/bin:/usr/sbin:/usr/libexec",
	"HOME=/var/mobile",
	"TMPDIR=/tmp",
	"SHELL=/bin/sh",
	"__CF_USER_TEXT_ENCODING=0x1F5:0x0:0x0",
	(char *)0
};

static void
do_exec(s64 fd, char *line)
{
	char *argv[32];
	int argc = 0;
	char *p = line;
	s64 pid;
	s64 rc;

	/* Split on spaces into argv. */
	while (*p != '\0' && argc < 31) {
		while (*p == ' ') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		argv[argc++] = p;
		while (*p != '\0' && *p != ' ') {
			p++;
		}
		if (*p == ' ') {
			*p++ = '\0';
		}
	}
	argv[argc] = (char *)0;

	/* raw SYS_fork leaves the child with a half-initialised mach/task state,
	 * so dyld aborts a dynamic child before it prints anything.  Spawn through
	 * the kernel's posix_spawn instead, which builds the child correctly.
	 * With no file-actions it inherits our 0/1/2, so point 1/2 at the socket
	 * first (the shell never writes its own fd 1/2 - it uses `fd`/`logfd` - so
	 * this does not disturb the command loop). */
	sys(SYS_dup2, fd, 1, 0, 0, 0, 0);
	sys(SYS_dup2, fd, 2, 0, 0, 0, 0);

	pid = 0;
	rc = sys(SYS_posix_spawn, (s64)&pid, (s64)argv[0], 0, 0,
	    (s64)argv, (s64)liuqin_exec_env);
	if (rc != 0) {
		out(fd, "exec: posix_spawn failed errno ");
		out_num(fd, -rc);
		out(fd, "\n");
		return;
	}
	{
		s64 status = 0;

		sys(SYS_wait4, pid, (s64)&status, 0, 0, 0, 0);
		out(fd, "exec: exit ");
		out_num(fd, (status >> 8) & 0xff);
		out(fd, " signal ");
		out_num(fd, status & 0x7f);
		out(fd, "\n");
	}
}

static void
serve(s64 fd)
{
	char line[512];

	out(fd, "liuqin-shell ready\n");
	for (;;) {
		u32 n = readline(fd, line, sizeof(line));

		if (n == (u32)-1) {
			return;
		}
		if (n == 0) {
			continue;
		}
		if (line[0] == 'e' && line[1] == 'x' && line[2] == 'e' &&
		    line[3] == 'c' && line[4] == ' ') {
			do_exec(fd, line + 5);
		} else if (line[0] == 'c' && line[1] == 'a' && line[2] == 't' &&
		    line[3] == ' ') {
			do_cat(fd, line + 4);
		} else if (line[0] == 'l' && line[1] == 's' &&
		    (line[2] == '\0' || line[2] == ' ')) {
			do_ls(fd, line[2] == ' ' ? line + 3 : "/");
		} else if (line[0] == 'p' && line[1] == 'w' && line[2] == 'd') {
			out(fd, "/\n");
		} else if (line[0] == 'i' && line[1] == 'd') {
			do_id(fd);
		} else if (line[0] == 'q' && line[1] == 'u' && line[2] == 'i' &&
		    line[3] == 't') {
			return;
		} else {
			out(fd, "commands: exec <path> [args] | cat <path> | "
			    "ls [dir] | pwd | quit\n");
		}
	}
}

int
main(void)
{
	log_open();
	log_str("liuqin-shell v2 started\n");
	for (;;) {
		s64 fd = dial();

		if (fd >= 0) {
			log_str("connected\n");
			serve(fd);
			sys(SYS_close, fd, 0, 0, 0, 0, 0);
			log_str("disconnected\n");
		}
		sleep3();
	}
	return 0;
}

#ifdef __aarch64__
/* -Wl,-e,___start makes ld64 emit LC_UNIXTHREAD with sp=0; nothing in the
 * kernel then sets a stack, so main's prologue faults on the first store.
 * Point sp at a real buffer here before jumping to main. */
#define SHELL_STACK_BYTES 0x20000u
u64 shell_stack[SHELL_STACK_BYTES / sizeof(u64)] __attribute__((aligned(16)));

__attribute__((naked)) void
__start(void)
{
	__asm__ volatile(
	    "adrp x9, _shell_stack@PAGE\n"
	    "add  x9, x9, _shell_stack@PAGEOFF\n"
	    "add  x9, x9, #0x20000\n"
	    "mov  sp, x9\n"
	    "b    _main\n"
	    :
	    :
	    : "x9", "memory");
}
#endif
