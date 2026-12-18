/*
    Copyright (c) 2006-2020 Chung, Hyung-Hwan. All rights reserved.

    Redistribution and use in source and binary forms, with or without
    modification, are permitted provided that the following conditions
    are met:
    1. Redistributions of source code must retain the above copyright
       notice, this list of conditions and the following disclaimer.
    2. Redistributions in binary form must reproduce the above copyright
       notice, this list of conditions and the following disclaimer in the
       documentation and/or other materials provided with the distribution.

    THIS SOFTWARE IS PROVIDED BY THE AUTHOR "AS IS" AND ANY EXPRESS OR
    IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
    OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
    IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
    INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
    NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
    DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
    THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
    (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
    THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "mod-sys.h"
#include "hawk-prv.h"
#include <hawk-fio.h>
#include <hawk-pio.h>
#include <hawk-dir.h>
#include <hawk-mux.h>

#if !defined(HAWK_SYS_NO_MUX)
#	define USE_MUX
#endif

#if defined(_WIN32)
#	include <winsock2.h>
#	include <windows.h>
#	include <io.h>
#	include <fcntl.h>
#	include <process.h>
#	include <tlhelp32.h>
#	include <tchar.h>
#elif defined(__OS2__)
#	define INCL_DOSPROCESS
#	define INCL_DOSEXCEPTIONS
#	define INCL_ERRORS
#	include <os2.h>
#elif defined(__DOS__)
#	include <dos.h>
#else
#	if !defined(_GNU_SOURCE)
#		define _GNU_SOURCE
#	endif

#	include "syscall.h"
#	include <sys/utsname.h>

#	include <sys/socket.h>

#	define ENABLE_TERMIOS
#	include <termios.h>
#	if defined(HAVE_PTY_H)
#		include <pty.h>
#	elif defined(HAVE_LIBUTIL_H)
#		include <libutil.h>
#	elif defined(HAVE_UTIL_H)
#		include <util.h>
#	endif

#	define ENABLE_SYSLOG /* enable libc's openlog, closelog, syslog */
#	include <syslog.h>

#endif

#include "skad-prv.h"
#include <stdlib.h> /* getenv, system */
#include <stdio.h> /* remove */
#include <time.h>
#include <errno.h>
#include <string.h>

#if defined(_WIN32)
/* syslog wire values for remote logging without a native syslog library. */
#	define LOG_EMERG    (0)
#	define LOG_ALERT    (1)
#	define LOG_CRIT     (2)
#	define LOG_ERR      (3)
#	define LOG_WARNING  (4)
#	define LOG_NOTICE   (5)
#	define LOG_INFO     (6)
#	define LOG_DEBUG    (7)
#	define LOG_KERN     (0 << 3)
#	define LOG_USER     (1 << 3)
#	define LOG_MAIL     (2 << 3)
#	define LOG_DAEMON   (3 << 3)
#	define LOG_AUTH     (4 << 3)
#	define LOG_SYSLOG   (5 << 3)
#	define LOG_LPR      (6 << 3)
#	define LOG_NEWS     (7 << 3)
#	define LOG_UUCP     (8 << 3)
#	define LOG_CRON     (9 << 3)
#	define LOG_AUTHPRIV (10 << 3)
#	define LOG_FTP      (11 << 3)
#	define LOG_LOCAL0   (16 << 3)
#	define LOG_LOCAL1   (17 << 3)
#	define LOG_LOCAL2   (18 << 3)
#	define LOG_LOCAL3   (19 << 3)
#	define LOG_LOCAL4   (20 << 3)
#	define LOG_LOCAL5   (21 << 3)
#	define LOG_LOCAL6   (22 << 3)
#	define LOG_LOCAL7   (23 << 3)
#	define LOG_PID      (0x01)
#	define LOG_CONS     (0x02)
#	define LOG_NDELAY   (0x08)
#	define LOG_NOWAIT   (0x10)
#endif

#if !defined(SIGKILL)
#	define SIGKILL (9)
#endif

#define DEFAULT_MODE (0777)

#if defined(_WIN32) || defined(__OS2__) || defined(__DOS__)
typedef int sys_mode_t;
#else
typedef mode_t sys_mode_t;
#endif

static HAWK_INLINE int is_sys_mode_valid (hawk_int_t mode)
{
	return mode >= 0 && (hawk_uintmax_t)mode <= (hawk_uintmax_t)HAWK_TYPE_MAX(sys_mode_t);
}

#define CLOSE_KEEPFD (1 << 0)

/* these must not conflict with F_RDLCK, F_WRLCK, F_UNLCK */
#define FLOCK_GET ((hawk_int_t)((hawk_uint_t)1 << 30))
#define FLOCK_WAIT ((hawk_int_t)((hawk_uint_t)1 << 31))

#if defined(SOCK_CLOEXEC)
#	define X_SOCK_CLOEXEC SOCK_CLOEXEC
#else
#	define X_SOCK_CLOEXEC (0) /* 0 is effectless for a bit flag */
#endif

#if defined(SOCK_NONBLOCK)
#	define X_SOCK_NONBLOCK SOCK_NONBLOCK
#else
#	define X_SOCK_NONBLOCK (0) /* 0 is effectless for a bit flag */
#endif

#if defined(SO_REUSEPORT)
#	define X_SO_REUSEPORT SO_REUSEPORT
#else
#	define X_SO_REUSEPORT (9999999) /* this must be a non-existent code */
#endif

#if defined(IUCLC)
#	define X_IUCLC IUCLC
#else
#	define X_IUCLC (0)
#endif

#if defined(IUTF8)
#	define X_IUTF8 IUTF8
#else
#	define X_IUTF8 (0)
#endif

#if defined(OXTABS)
#	define X_OXTABS OXTABS
#else
#	define X_OXTABS (0)
#endif

#if defined(ONOEOT)
#	define X_ONOEOT ONOEOT
#else
#	define X_ONOEOT (0)
#endif

/*
 * IMPLEMENTATION NOTE:
 *   - hard failure only if it cannot make a final return value. (e.g. fnc_errmsg, fnc_fork, fnc_getpid)
 *   - soft failure if it cannot make a value for pass-by-referece argument (e.g. fnc_pipe)
 *   - soft failure for all other types of errors
 */

/* ------------------------------------------------------------------------ */

typedef enum syslog_type_t syslog_type_t;
enum syslog_type_t
{
	SYSLOG_LOCAL,
	SYSLOG_REMOTE,
};

typedef struct rtx_data_t rtx_data_t;

struct mod_ctx_t
{
	hawk_rbt_t* rtxtab;
};
typedef struct mod_ctx_t mod_ctx_t;

/* ------------------------------------------------------------------------ */

#if defined(HAWK_NSIG)
#	define SYS_NSIG HAWK_NSIG
#elif defined(NSIG)
#	define SYS_NSIG NSIG
#elif defined(SIGRTMAX)
#	define SYS_NSIG (SIGRTMAX + 1)
#else
#	define SYS_NSIG 64
#endif

typedef void (*hawk_sig_handler_t)(int);

enum sys_node_data_type_t
{
	SYS_NODE_DATA_TYPE_FILE = (1 << 0),
	SYS_NODE_DATA_TYPE_SCK  = (1 << 1),
	SYS_NODE_DATA_TYPE_DIR  = (1 << 2),
	SYS_NODE_DATA_TYPE_MUX  = (1 << 3)
};
typedef enum sys_node_data_type_t sys_node_data_type_t;

enum sys_node_data_flag_t
{
	SYS_NODE_DATA_FLAG_IN_MUX = (1 << 0),
	SYS_NODE_DATA_FLAG_OPENFD = (1 << 1), /* created by openfd() */
	SYS_NODE_DATA_FLAG_MAY_SHARE_FD = (1 << 2), /* a matching wrapper was found */
	SYS_NODE_DATA_FLAG_MUX_NOAUTODEL = (1 << 3)
};
typedef enum sys_node_data_flag_t sys_node_data_flag_t;


#if defined(_WIN32)
typedef SOCKET sys_socket_t;
#define SYS_INVALID_SOCKET INVALID_SOCKET
#define SYS_NODE_SOCKET(node) ((node)->ctx.u.file.sck)
#define close_sys_socket(sck) closesocket(sck)
#else
typedef int sys_socket_t;
#define SYS_INVALID_SOCKET (-1)
#define SYS_NODE_SOCKET(node) ((node)->ctx.u.file.fd)
#define close_sys_socket(sck) close(sck)
#endif

struct sys_node_data_file_t
{
	int fd;
#if defined(_WIN32)
	/* TODO: unify fd and sck */
	/* the current implementation shares this struct for both SCK and FILE.
	 * for SCK, fd ramains -1 on win32.  this added field looks redundant
	 * but enhancing it leads to changing existing code to selectvely use
	 * the right field and call the right functions(e.g. closesocket vs close).
	 * so keep it as an exitra field for now. */
	sys_socket_t sck;
#endif
	void* mux; /* if SYS_NODE_DATA_FLAG_IN_MUX is set, this is set to a valid pointer. it is of the void* type since sys_node_t is not available yet. */
	void* x_prev;
	void* x_next;
	hawk_uint32_t mux_events;
#if defined(USE_MUX)
	hawk_mux_token_t mux_token;
	int mux_armed;
	int mux_registered;
#endif
	hawk_bch_t* readbuf;
	hawk_oow_t readbuf_capa;
	hawk_oow_t readbuf_len;
};
typedef struct sys_node_data_file_t sys_node_data_file_t;

struct sys_node_data_mux_t
{
#if defined(USE_MUX)
	hawk_mux_t* mux;
	hawk_mux_evt_t* x_evt;
	int rebuild_pending; /* repair before the next add/mod or wait */
#endif
	void* x_first;
	void* x_last;
	hawk_oow_t x_count;
	hawk_oow_t x_evt_max;
	hawk_oow_t x_evt_count;
};
typedef struct sys_node_data_mux_t sys_node_data_mux_t;

struct sys_node_data_t
{
	sys_node_data_type_t type;
	int flags;
	union
	{
		sys_node_data_file_t file; /* shared for both FILE and SCK */
		hawk_dir_t* dir;
		sys_node_data_mux_t mux;
	} u;
};
typedef struct sys_node_data_t sys_node_data_t;

struct sys_list_data_t
{
	hawk_ooch_t errmsg[256];
	hawk_ooch_t skadbuf[2][256];
	hawk_oow_t openfd_count; /* live nodes created by openfd(), including invalidated ones */
#if defined(__HAIKU__)
	int mktime_before_epoch; /* native mktime() advances negative timestamps by one second */
#endif
#if defined(USE_MUX)
	hawk_uint32_t mux_generation; /* last mux registration generation. wraps around to 1, never 0. see resolve_mux_token() */
#endif
};
typedef struct sys_list_data_t sys_list_data_t;

#define __IDMAP_NODE_T_DATA sys_node_data_t ctx;
#define __IDMAP_LIST_T_DATA sys_list_data_t ctx;
#define __IDMAP_LIST_T sys_list_t
#define __IDMAP_NODE_T sys_node_t
#define __INIT_IDMAP_LIST __init_sys_list
#define __FINI_IDMAP_LIST __fini_sys_list
#define __MAKE_IDMAP_NODE __new_sys_node
#define __FREE_IDMAP_NODE __free_sys_node
#include "idmap-imp.h"

struct rtx_data_t
{
	sys_list_t sys_list;
	mod_ctx_t* mctx;

	struct
	{
		hawk_uint8_t __static_buf[256];
		hawk_uint8_t* ptr;
		hawk_oow_t capa;
		hawk_oow_t len;
	} pack;

	/* syslog data */
	struct
	{
		syslog_type_t type;
		char* ident;
		hawk_skad_t skad;
		int syslog_opened; // has openlog() been called?
		int opt;
		int fac;
		sys_socket_t sck;
		hawk_becs_t* dmsgbuf;
	} log;
};
enum mux_ctl_cmd_t
{
	MUX_CTL_ADD = HAWK_MUX_ADD,
	MUX_CTL_DEL = HAWK_MUX_DEL,
	MUX_CTL_MOD = HAWK_MUX_MOD
};
typedef enum mux_ctl_cmd_t mux_ctl_cmd_t;

enum mux_evt_code_t
{
	MUX_EVT_IN = HAWK_MUX_IN,
	MUX_EVT_OUT = HAWK_MUX_OUT,
	MUX_EVT_ERR = HAWK_MUX_ERR,
	MUX_EVT_HUP = HAWK_MUX_HUP,
	MUX_EVT_ONESHOT = HAWK_MUX_ONESHOT
};

#define MUX_FLAG_NOAUTODEL (1 << 0)

/* ------------------------------------------------------------------------ */

#define ERRNUM_TO_RC(errnum) (-((hawk_int_t)errnum))

static hawk_int_t copy_error_to_sys_list (hawk_rtx_t* rtx, sys_list_t* sys_list)
{
	hawk_errnum_t errnum = hawk_rtx_geterrnum(rtx);
	hawk_copy_oocstr(sys_list->ctx.errmsg, HAWK_COUNTOF(sys_list->ctx.errmsg), hawk_rtx_geterrmsg(rtx));
	return ERRNUM_TO_RC(errnum);
}

static HAWK_INLINE_ALWAYS void clear_error_on_sys_list (hawk_rtx_t* rtx, sys_list_t* sys_list)
{
	sys_list->ctx.errmsg[0] = '\0';
}

static hawk_int_t set_error_on_sys_list (hawk_rtx_t* rtx, sys_list_t* sys_list, hawk_errnum_t errnum, const hawk_ooch_t* errfmt, ...)
{
	va_list ap;
	if (errfmt)
	{
		va_start(ap, errfmt);
		hawk_rtx_vfmttooocstr(rtx, sys_list->ctx.errmsg, HAWK_COUNTOF(sys_list->ctx.errmsg), errfmt, ap);
		va_end(ap);
	}
	else
	{
		hawk_rtx_fmttooocstr(rtx, sys_list->ctx.errmsg, HAWK_COUNTOF(sys_list->ctx.errmsg), HAWK_T("%js"), hawk_geterrstr(hawk_rtx_gethawk(rtx))(errnum));
	}
	return ERRNUM_TO_RC(errnum);
}

static hawk_int_t set_error_on_sys_list_with_errno (hawk_rtx_t* rtx, sys_list_t* sys_list, const hawk_ooch_t* title)
{
	int err = errno;

	if (title)
		hawk_rtx_fmttooocstr(rtx, sys_list->ctx.errmsg, HAWK_COUNTOF(sys_list->ctx.errmsg), HAWK_T("%js - %hs"), title, strerror(err));
	else
		hawk_rtx_fmttooocstr(rtx, sys_list->ctx.errmsg, HAWK_COUNTOF(sys_list->ctx.errmsg), HAWK_T("%hs"), strerror(err));
	return ERRNUM_TO_RC(hawk_errno_to_errnum(err));
}

static hawk_int_t set_error_on_sys_list_with_socket_error (hawk_rtx_t* rtx, sys_list_t* sys_list, const hawk_ooch_t* title)
{
#if defined(_WIN32)
	int err = WSAGetLastError();
	hawk_errnum_t num;

	switch (err)
	{
		case WSAEINTR: num = HAWK_EINTR; break;
		case WSAEACCES: num = HAWK_EACCES; break;
		case WSAEINVAL: case WSAENOTSOCK: case WSAEFAULT: num = HAWK_EINVAL; break;
		case WSAEWOULDBLOCK: num = HAWK_EAGAIN; break;
		case WSAEINPROGRESS: case WSAEALREADY: num = HAWK_EINPROG; break;
		case WSAENOBUFS: num = HAWK_ENOMEM; break;
		case WSAEMFILE: num = HAWK_ENOHND; break;
		case WSAETIMEDOUT: num = HAWK_ETMOUT; break;
		case WSAEOPNOTSUPP: case WSAEAFNOSUPPORT: case WSAEPROTONOSUPPORT: num = HAWK_ENOSUP; break;
		case WSAECONNRESET: case WSAECONNABORTED: case WSAESHUTDOWN: num = HAWK_EPIPE; break;
		default: num = HAWK_ESYSERR; break;
	}
	return set_error_on_sys_list(rtx, sys_list, num, HAWK_T("%js - socket error %d"), title? title: HAWK_T("socket operation failed"), err);
#else
	return set_error_on_sys_list_with_errno(rtx, sys_list, title);
#endif
}

static void set_errmsg_on_sys_list (hawk_rtx_t* rtx, sys_list_t* sys_list, const hawk_ooch_t* errfmt, ...)
{
	if (errfmt)
	{
		va_list ap;
		va_start(ap, errfmt);
		hawk_rtx_vfmttooocstr(rtx, sys_list->ctx.errmsg, HAWK_COUNTOF(sys_list->ctx.errmsg), errfmt, ap);
		va_end(ap);
	}
	else
	{
		hawk_copy_oocstr(sys_list->ctx.errmsg, HAWK_COUNTOF(sys_list->ctx.errmsg), hawk_rtx_geterrmsg(rtx));
	}
}

static const hawk_bch_t* get_machine_name_for_build (void)
{
#if defined(__x86_64__) || defined(_M_X64)
	return "x86_64";
#elif defined(__i386__) || defined(_M_IX86)
	return "x86";
#elif defined(__aarch64__) || defined(_M_ARM64)
	return "aarch64";
#elif defined(__arm__) || defined(_M_ARM)
	return "arm";
#elif defined(__powerpc64__) || defined(__ppc64__)
	return "ppc64";
#elif defined(__powerpc__) || defined(__ppc__) || defined(_M_PPC)
	return "ppc";
#elif defined(__mips64)
	return "mips64";
#elif defined(__mips__)
	return "mips";
#elif defined(__riscv) && (__riscv_xlen == 64)
	return "riscv64";
#elif defined(__riscv) && (__riscv_xlen == 32)
	return "riscv32";
#elif defined(__sparc64__)
	return "sparc64";
#elif defined(__sparc__)
	return "sparc";
#else
	return "unknown";
#endif
}

static void copy_bcstr_to_oocstr (hawk_rtx_t* rtx, hawk_ooch_t* buf, hawk_oow_t capa, const hawk_bch_t* str)
{
	hawk_rtx_fmttooocstr(rtx, buf, capa, HAWK_T("%hs"), str);
}

/* ------------------------------------------------------------------------ */

static int set_sys_output_pair (hawk_rtx_t* rtx, hawk_val_ref_t* ref1, hawk_int_t num1, hawk_val_ref_t* ref2, hawk_int_t num2)
{
	hawk_val_t* val1, * val2;
	int n;

	val1 = hawk_rtx_makeintval_inline(rtx, num1);
	if (HAWK_UNLIKELY(!val1)) return -1;
	hawk_rtx_refupval_inline(rtx, val1);
	val2 = hawk_rtx_makeintval_inline(rtx, num2);
	if (HAWK_UNLIKELY(!val2))
	{
		hawk_rtx_refdownval_inline(rtx, val1);
		return -1;
	}
	hawk_rtx_refupval_inline(rtx, val2);
	n = hawk_rtx_setrefvalpair(rtx, ref1, val1, ref2, val2);
	hawk_rtx_refdownval_inline(rtx, val2);
	hawk_rtx_refdownval_inline(rtx, val1);
	return n;
}

static void mark_shared_sys_fd (sys_list_t* list, sys_node_t* node)
{
	hawk_oow_t i;
	int fd = node->ctx.u.file.fd;

	if (fd < 0) return;

	/* it's called for sys::openfd().
	 * while seemingly simple, sys::openfd() gives quite some trouble
	 * in term of implementation because any file descriptors can be
	 * used. it scans the same file descriptors and mark them shared.
	 * if the mark is set, close_shared_sys_fd() is called instead of
	 * directy close upon sys::close().
	 *
	 * [NOTE] this linear search could be slow. TODO: need enhancement */
	for (i = 0; i < list->map.high; i++)
	{
		sys_node_t* other = list->map.tab[i];

		if (other && other != node &&
		    (other->ctx.type == SYS_NODE_DATA_TYPE_FILE ||
		     other->ctx.type == SYS_NODE_DATA_TYPE_SCK) &&
		    other->ctx.u.file.fd == fd)
		{
			node->ctx.flags |= SYS_NODE_DATA_FLAG_MAY_SHARE_FD;
			other->ctx.flags |= SYS_NODE_DATA_FLAG_MAY_SHARE_FD;
		}
	}
}

static sys_node_t* new_sys_node_fd (hawk_rtx_t* rtx, sys_list_t* list, int fd, int flags)
{
	sys_node_t* node;

	node = __new_sys_node(rtx, list);
	if (!node) return HAWK_NULL;

	HAWK_MEMSET(&node->ctx, 0, HAWK_SIZEOF(node->ctx));
	node->ctx.type = SYS_NODE_DATA_TYPE_FILE;
	node->ctx.flags = flags;
	node->ctx.u.file.fd = fd;
#if defined(_WIN32)
	node->ctx.u.file.sck = SYS_INVALID_SOCKET;
#endif
	/* An imported descriptor can alias an existing node or precede an OS
	 * allocation of the same number. Mark both sides in either order. */
	if ((flags & SYS_NODE_DATA_FLAG_OPENFD) || list->ctx.openfd_count > 0)
		mark_shared_sys_fd(list, node);
	if (flags & SYS_NODE_DATA_FLAG_OPENFD) list->ctx.openfd_count++;
	return node;
}

static sys_node_t* new_sys_node_sck (hawk_rtx_t* rtx, sys_list_t* list, sys_socket_t sck)
{
	sys_node_t* node;

	node = new_sys_node_fd(rtx, list, -1, 0);
	if (!node) return HAWK_NULL;
	node->ctx.type = SYS_NODE_DATA_TYPE_SCK;
	SYS_NODE_SOCKET(node) = sck;
	/* On POSIX, the socket descriptor is installed after new_sys_node_fd().
	 * On Windows, the CRT descriptor remains -1 and cannot alias a SOCKET. */
	if (list->ctx.openfd_count > 0) mark_shared_sys_fd(list, node);
	return node;
}

static sys_node_t* new_sys_node_dir (hawk_rtx_t* rtx, sys_list_t* list, hawk_dir_t* dir)
{
	sys_node_t* node;

	node = __new_sys_node(rtx, list);
	if (!node) return HAWK_NULL;

	HAWK_MEMSET(&node->ctx, 0, HAWK_SIZEOF(node->ctx));
	node->ctx.type = SYS_NODE_DATA_TYPE_DIR;
	node->ctx.flags = 0;
	node->ctx.u.dir = dir;
	return node;
}

static sys_node_t* new_sys_node_mux (hawk_rtx_t* rtx, sys_list_t* list, hawk_mux_t* mux)
{
	sys_node_t* node;

	node = __new_sys_node(rtx, list);
	if (!node) return HAWK_NULL;

	HAWK_MEMSET(&node->ctx, 0, HAWK_SIZEOF(node->ctx));
	node->ctx.type = SYS_NODE_DATA_TYPE_MUX;
	node->ctx.flags = 0;
#if defined(USE_MUX)
	node->ctx.u.mux.mux = mux;
#endif
	return node;
}

static void chain_sys_node_to_mux_node (sys_node_t* mux_node, sys_node_t* node)
{
	sys_node_data_mux_t* mux_data = &mux_node->ctx.u.mux;
	sys_node_data_file_t* file_data = &node->ctx.u.file;

	HAWK_ASSERT(!(node->ctx.flags & SYS_NODE_DATA_FLAG_IN_MUX));
	node->ctx.flags |= SYS_NODE_DATA_FLAG_IN_MUX;

	file_data->mux = mux_node;
	file_data->x_prev = HAWK_NULL;
	file_data->x_next = mux_data->x_first;
	if (mux_data->x_first) ((sys_node_t*)mux_data->x_first)->ctx.u.file.x_prev = node;
	else mux_data->x_last = node;
	mux_data->x_first = node;
	mux_data->x_count++;
}

static void unchain_sys_node_from_mux_node (sys_node_t* mux_node, sys_node_t* node)
{
	sys_node_data_mux_t* mux_data = &mux_node->ctx.u.mux;
	sys_node_data_file_t* file_data = &node->ctx.u.file;

	HAWK_ASSERT(node->ctx.flags & SYS_NODE_DATA_FLAG_IN_MUX);
	node->ctx.flags &= ~(SYS_NODE_DATA_FLAG_IN_MUX | SYS_NODE_DATA_FLAG_MUX_NOAUTODEL);

	if (file_data->x_prev) ((sys_node_t*)file_data->x_prev)->ctx.u.file.x_next = file_data->x_next;
	else mux_data->x_first = file_data->x_next;
	if (file_data->x_next) ((sys_node_t*)file_data->x_next)->ctx.u.file.x_prev = file_data->x_prev;
	else mux_data->x_last = file_data->x_prev;
	mux_data->x_count--;

	file_data->mux = HAWK_NULL;
	file_data->x_prev = HAWK_NULL;
	file_data->x_next = HAWK_NULL;
#if defined(USE_MUX)
	HAWK_MUX_TOKEN_CLEAR(file_data->mux_token);
	file_data->mux_armed = 0;
	file_data->mux_registered = 0;
#endif
}

static void nullify_mux_data (sys_node_data_mux_t* mux_data, sys_node_t* node)
{
	hawk_oow_t i;

	for (i = 0; i < mux_data->x_evt_count; i++)
	{
	#if defined(USE_MUX)
		if (HAWK_MUX_TOKEN_EQ(mux_data->x_evt[i].token, node->ctx.u.file.mux_token))
		{
			/* nullify the event in the event array to prevent normal access by sys::getmuxevt() */
			HAWK_MUX_TOKEN_CLEAR(mux_data->x_evt[i].token);
		}
	#endif
	}
}

#if defined(USE_MUX)
static hawk_int_t copy_mux_error_to_sys_list (hawk_rtx_t* rtx, sys_list_t* list, hawk_mux_t* mux, const hawk_ooch_t* context)
{
	hawk_gem_t* gem = hawk_mux_getgem(mux);

	return set_error_on_sys_list(rtx, list, hawk_gem_geterrnum(gem),
		HAWK_T("%s%s%s"), context? context: HAWK_T(""), context? HAWK_T(" - "): HAWK_T(""), hawk_gem_geterrmsg(gem));
}

static int rebuild_mux (sys_node_t* mux_node)
{
	sys_node_data_mux_t* mux_data = &mux_node->ctx.u.mux;
	hawk_mux_t* old = mux_data->mux;
	hawk_gem_t* gem = hawk_mux_getgem(old);
	hawk_mux_t* mux;
	hawk_errinf_t errinf;
	sys_node_t* node;

	HAWK_ASSERT(mux_data->rebuild_pending != 0);

	mux = hawk_mux_open(gem->mmgr, 0, gem->cmgr, hawk_mux_getbackend(old), &errinf);
	if (!mux)
	{
		hawk_gem_seterrinf(gem, &errinf);
		return -1;
	}

	for (node = mux_data->x_first; node; node = node->ctx.u.file.x_next)
	{
		if (!node->ctx.u.file.mux_armed) continue;
		if (hawk_mux_ctl(mux, HAWK_MUX_ADD, SYS_NODE_SOCKET(node),
			node->ctx.u.file.mux_events, node->ctx.u.file.mux_token) <= -1)
		{
			hawk_gem_geterrinf(hawk_mux_getgem(mux), &errinf);
			hawk_mux_close(mux, HAWK_NULL);
			hawk_gem_seterrinf(gem, &errinf);
			return -1;
		}
	}

	/* Replace only after all remaining armed watches have been installed. */
	hawk_mux_close(old, HAWK_NULL);
	mux_data->mux = mux;
	mux_data->rebuild_pending = 0;
	for (node = mux_data->x_first; node; node = node->ctx.u.file.x_next)
		node->ctx.u.file.mux_registered = node->ctx.u.file.mux_armed;
	return 0;
}

/* a mux token identifies one registration of a file or socket node with a mux.
 * it is made of two 32-bit parts:
 *
 *   low 32 bits  - the node id, i.e. the slot index in list->map.tab.
 *   high 32 bits - the registration generation taken from
 *                  list->ctx.mux_generation, incremented on every ADD.
 *
 * the id lets an event be traced back to its node by index instead of by
 * pointer, so a stale event can never dereference a freed node.
 *
 * the id alone is not enough because ids are reused. sys::waitonmux() copies
 * ready events into x_evt[] and sys::getmuxevt() reads them later. between the
 * two calls, a script may close a node and open another one that gets the
 * same slot id (often the same OS descriptor, too), and add it to the mux.
 * an event left over from the old registration would then be reported for
 * the new one. the generation makes the tokens of the two registrations
 * differ, so the full token comparison below rejects the stale event.
 * a MOD keeps the token as it changes the same registration.
 *
 * the generation is allowed to wrap around, skipping 0, instead of failing
 * ADD forever once it reaches its maximum, which a long-running program that
 * adds and deletes watches frequently could hit within days. wrapping is safe
 * in practice because:
 *
 *  - a stale event lives in x_evt[] only until the next sys::waitonmux()
 *    overwrites the array.
 *  - nullify_mux_data() already clears the pending events of a node when it
 *    leaves the mux or is closed. the generation is a second line of defence.
 *  - a false match would need an uncleared stale event, a new registration in
 *    the same slot and exactly 2^32 ADDs in between, all within the window of
 *    a single sys::waitonmux() result.
 *
 * since the generation is never 0, a valid token is never all zero. an all-zero
 * token marks an event cleared by nullify_mux_data() and is rejected here.
 *
 * the token works the same way with every mux backend. hawk_mux_ctl() keeps it
 * in its watch and hawk_mux_wait() copies it into each returned event. it is
 * never given to the kernel:
 *
 *  epoll  - the kernel gets a separate cookie from mux.c, along with the
 *           descriptor, that filters out events of an older registration at
 *           the kernel level, e.g. one kept alive by a dup()'d descriptor.
 *  kqueue - the kernel gets the same cookie as udata.
 *  poll   - nothing is kept in the kernel between waits. the native arrays
 *  select   are rebuilt from the watches on every wait.
 *
 * the cookie protects the window inside hawk_mux_wait(). the token protects
 * the window after it, while the events sit in x_evt[]. see the comment above
 * struct mux_watch_t in mux.c for the details of the cookie.
 */
static sys_node_t* resolve_mux_token (sys_list_t* list, sys_node_t* mux_node, hawk_mux_token_t token)
{
	hawk_uint32_t id = HAWK_MUX_TOKEN_LO(token);
	sys_node_t* node;

	if (HAWK_MUX_TOKEN_ISZERO(token) || (hawk_uintmax_t)id >= (hawk_uintmax_t)list->map.high) return HAWK_NULL;
	node = list->map.tab[id];
	if (!node || !(node->ctx.type & (SYS_NODE_DATA_TYPE_FILE | SYS_NODE_DATA_TYPE_SCK)) ||
	    !(node->ctx.flags & SYS_NODE_DATA_FLAG_IN_MUX) || node->ctx.u.file.mux != mux_node ||
	    !HAWK_MUX_TOKEN_EQ(node->ctx.u.file.mux_token, token)) return HAWK_NULL;
	return node;
}
#endif

static int del_from_mux (hawk_rtx_t* rtx, sys_node_t* fd_node, int force)
{
	int rx = 0;

	/* force overrides the registration's cleanup policy for explicit deletion.
	 * local membership and cached events are always released. */
	if (fd_node->ctx.flags & SYS_NODE_DATA_FLAG_IN_MUX)
	{
		sys_node_t* mux_node;

		switch (fd_node->ctx.type)
		{
			case SYS_NODE_DATA_TYPE_FILE:
			case SYS_NODE_DATA_TYPE_SCK:
				mux_node = (sys_node_t*)fd_node->ctx.u.file.mux;
			#if defined(USE_MUX)
				/* hawk_mux_ctl with HAWK_MUX_DEL ignores the last parameters anyways */
				if (fd_node->ctx.u.file.mux_registered &&
				    (force || !(fd_node->ctx.flags & SYS_NODE_DATA_FLAG_MUX_NOAUTODEL)) &&
				    hawk_mux_ctl(mux_node->ctx.u.mux.mux, HAWK_MUX_DEL, SYS_NODE_SOCKET(fd_node), 0, fd_node->ctx.u.file.mux_token) <= -1)
				{
					rx = -1;
					mux_node->ctx.u.mux.rebuild_pending = 1;
				}
			#endif
				nullify_mux_data(&mux_node->ctx.u.mux, fd_node);
				unchain_sys_node_from_mux_node (mux_node, fd_node);
				break;

			default:
				/* do nothing */
				fd_node->ctx.flags &= ~(SYS_NODE_DATA_FLAG_IN_MUX | SYS_NODE_DATA_FLAG_MUX_NOAUTODEL);
				break;
		}
	}

	return rx;
}

static void purge_mux_members (hawk_rtx_t* rtx, sys_node_t* mux_node)
{
	while (mux_node->ctx.u.mux.x_first)
	{
		del_from_mux(rtx, mux_node->ctx.u.mux.x_first, 0);
	}
}

static int close_shared_sys_fd (hawk_rtx_t* rtx, sys_list_t* list, int fd)
{
	hawk_oow_t i;

	HAWK_ASSERT(fd >= 0);

	/* two openfd() handles can wrap the same descriptor.
	 * closing one invalidates the descriptor used by the other’s epoll registration.
	 * the ignored EPOLL_CTL_DEL failure then leaves a watch pointing to a released
	 * node while another duplicate keeps the underlying pipe alive.
	 *
	 * only nodes marked MAY_SHARE_FD need this linear search on close().
	 * the flag is kept until the node is freed, even if an alias is released
	 * with C_KEEPFD in the meantime.
	 */
	for (i = 0; i < list->map.high; i++)
	{
		sys_node_t* node = list->map.tab[i];

		if (node &&
		    (node->ctx.type == SYS_NODE_DATA_TYPE_FILE ||
		     node->ctx.type == SYS_NODE_DATA_TYPE_SCK) &&
		    node->ctx.u.file.fd == fd)
		{
			/* release every local watch while the descriptor is still valid. */
			del_from_mux(rtx, node, 0);
			node->ctx.u.file.fd = -1;
			node->ctx.u.file.readbuf_len = 0;
		}
	}
	return close(fd);
}

static void replace_sys_fd_node (hawk_rtx_t* rtx, sys_node_t* node, sys_node_data_type_t type)
{
#if defined(USE_MUX)
	if (node->ctx.flags & SYS_NODE_DATA_FLAG_IN_MUX)
	{
		sys_node_t* mux_node = node->ctx.u.file.mux;

		/* the descriptor now names a different open file description. deleting
		 * through it cannot remove the old watch; rebuild without this member. */
		nullify_mux_data(&mux_node->ctx.u.mux, node);
		unchain_sys_node_from_mux_node(mux_node, node);
		mux_node->ctx.u.mux.rebuild_pending = 1;
	}
#else
	del_from_mux(rtx, node, 1);
#endif
	node->ctx.u.file.readbuf_len = 0;
	node->ctx.type = type;
}

static void replace_sys_fd (hawk_rtx_t* rtx, sys_list_t* list, sys_node_t* target, sys_node_data_type_t type)
{
	hawk_oow_t i;
	int fd = target->ctx.u.file.fd;

	if (!(target->ctx.flags & SYS_NODE_DATA_FLAG_MAY_SHARE_FD))
	{
		replace_sys_fd_node(rtx, target, type);
		return;
	}

	for (i = 0; i < list->map.high; i++)
	{
		sys_node_t* node = list->map.tab[i];

		if (node && (node->ctx.type == SYS_NODE_DATA_TYPE_FILE || node->ctx.type == SYS_NODE_DATA_TYPE_SCK) &&
		    node->ctx.u.file.fd == fd) replace_sys_fd_node(rtx, node, type);
	}
}

static hawk_int_t free_sys_node (hawk_rtx_t* rtx, sys_list_t* list, sys_node_t* node, int report_error)
{
	hawk_int_t rx = 0;

	/* Explicit closes report OS errors before releasing the node. Cleanup
	 * after another failure must preserve the original module diagnostic.
	 * Always release the wrapper; do not retry a close that may have already
	 * released its descriptor, which another thread could reuse. */
	switch (node->ctx.type)
	{
		case SYS_NODE_DATA_TYPE_FILE:
		case SYS_NODE_DATA_TYPE_SCK:
			del_from_mux(rtx, node, 0);
			if (node->ctx.u.file.readbuf) hawk_rtx_freemem(rtx, node->ctx.u.file.readbuf);
			node->ctx.u.file.readbuf = HAWK_NULL;
			node->ctx.u.file.readbuf_capa = 0;
			node->ctx.u.file.readbuf_len = 0;
		#if defined(_WIN32)
			if (node->ctx.type == SYS_NODE_DATA_TYPE_SCK && SYS_NODE_SOCKET(node) != SYS_INVALID_SOCKET)
			{
				if (close_sys_socket(SYS_NODE_SOCKET(node)) <= -1 && report_error)
					rx = set_error_on_sys_list_with_socket_error(rtx, list, HAWK_T("unable to close socket"));
				SYS_NODE_SOCKET(node) = SYS_INVALID_SOCKET;
			}
		#endif
			if (node->ctx.u.file.fd >= 0)
			{
				int fd = node->ctx.u.file.fd;
				int n;
				if (node->ctx.flags & SYS_NODE_DATA_FLAG_MAY_SHARE_FD)
				{
					n = close_shared_sys_fd(rtx, list, fd);
				}
				else
				{
					n = close(fd);
					node->ctx.u.file.fd = -1;
				}
				if (n <= -1 && report_error && rx == 0)
					rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to close file descriptor"));
			}
			break;

		case SYS_NODE_DATA_TYPE_DIR:
			if (node->ctx.u.dir)
			{
				hawk_dir_close(node->ctx.u.dir);
				node->ctx.u.dir = HAWK_NULL;
			}
			break;

		case SYS_NODE_DATA_TYPE_MUX:
		#if defined(USE_MUX)
			purge_mux_members(rtx, node);
			if (node->ctx.u.mux.mux)
			{
				hawk_errinf_t errinf;

				if (hawk_mux_close(node->ctx.u.mux.mux, &errinf) <= -1 && report_error)
					rx = set_error_on_sys_list(rtx, list, errinf.num, HAWK_T("unable to close multiplexer - %s"), errinf.msg);
				node->ctx.u.mux.mux = HAWK_NULL;
			}
			if (node->ctx.u.mux.x_evt)
			{
				hawk_rtx_freemem(rtx, node->ctx.u.mux.x_evt);
				node->ctx.u.mux.x_evt = HAWK_NULL;
			}
			node->ctx.u.mux.x_evt_max = 0;
			node->ctx.u.mux.x_evt_count = 0;
		#endif
			break;
	}
	if (node->ctx.flags & SYS_NODE_DATA_FLAG_OPENFD)
	{
		HAWK_ASSERT(list->ctx.openfd_count > 0);
		list->ctx.openfd_count--;
	}
	__free_sys_node(rtx, list, node);
	return rx;
}

/* ------------------------------------------------------------------------ */

static HAWK_INLINE rtx_data_t* rtx_to_data (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	mod_ctx_t* mctx = (mod_ctx_t*)fi->mod->ctx;
	hawk_rbt_pair_t* pair;
	hawk_errinf_t errinf;

	/* init/fini modify the shared tree under the module mutex. Protect
	 * searches too, but release the mutex before using this runtime's data. */
	if (hawk_mtx_lock(rtx->hawk->modmtx, HAWK_NULL) <= -1)
	{
		hawk_geterrinf(rtx->hawk, &errinf);
		hawk_rtx_seterrinf(rtx, &errinf);
		return HAWK_NULL;
	}
	pair = hawk_rbt_search(mctx->rtxtab, &rtx, HAWK_SIZEOF(rtx));
	hawk_mtx_unlock(rtx->hawk->modmtx);
	HAWK_ASSERT(pair != HAWK_NULL);
	return (rtx_data_t*)HAWK_RBT_VPTR(pair);
}

static HAWK_INLINE sys_list_t* rtx_to_sys_list (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	rtx_data_t* data;

	data = rtx_to_data(rtx, fi);
	return data? &data->sys_list: HAWK_NULL;
}

static HAWK_INLINE sys_node_t* get_sys_list_node (sys_list_t* sys_list, hawk_int_t id)
{
	if (id < 0 || id >= sys_list->map.high || !sys_list->map.tab[id]) return HAWK_NULL;
	return sys_list->map.tab[id];
}

/* ------------------------------------------------------------------------ */

static sys_node_t* get_sys_list_node_with_arg (hawk_rtx_t* rtx, sys_list_t* sys_list, hawk_val_t* arg, int node_type, hawk_int_t* rx)
{
	hawk_int_t id;
	sys_node_t* sys_node;

	if (hawk_rtx_valtoint_inline(rtx, arg, &id) <= -1)
	{
		*rx = ERRNUM_TO_RC(hawk_rtx_geterrnum(rtx));
		set_errmsg_on_sys_list(rtx, sys_list, HAWK_T("illegal handle value"));
		return HAWK_NULL;
	}
	else if (!(sys_node = get_sys_list_node(sys_list, id)))
	{
		*rx = ERRNUM_TO_RC(HAWK_EINVAL);
		set_errmsg_on_sys_list(rtx, sys_list, HAWK_T("invalid handle - %zd"), (hawk_oow_t)id);
		return HAWK_NULL;
	}

	if (!(sys_node->ctx.type & node_type))
	{
		/* the handle is found but is not of the desired type */
		*rx = ERRNUM_TO_RC(HAWK_EINVAL);
		set_errmsg_on_sys_list(rtx, sys_list, HAWK_T("wrong handle type"));
		return HAWK_NULL;
	}

	return sys_node;
}

/* ------------------------------------------------------------------------ */

static int fnc_errmsg (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* retv;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	retv = hawk_rtx_makestrvalwithoocstr(rtx, sys_list->ctx.errmsg);
	if (!retv) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

/* ------------------------------------------------------------------------ */

static int fnc_close (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx = ERRNUM_TO_RC(HAWK_ENOERR);
	hawk_int_t cflags = 0;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE | SYS_NODE_DATA_TYPE_SCK, &rx);

	if (sys_node)
	{
		hawk_oow_t nargs = hawk_rtx_getnargs(rtx);

		/* although free_sys_node can handle other types, sys::close() is allowed to
		 * close nodes of the SYS_NODE_DATA_TYPE_FILE type only */
		if (nargs >= 2 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &cflags) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
		if (cflags < 0) cflags = 0;

		if (cflags & CLOSE_KEEPFD)  /* this flag applies to file descriptors only */
		{
			del_from_mux(rtx, sys_node, 0); /* release local mux membership although the descriptor is kept unclosed */
			sys_node->ctx.u.file.fd = -1; /* ownership of the descriptor stays with the caller */
		#if defined(_WIN32)
			SYS_NODE_SOCKET(sys_node) = SYS_INVALID_SOCKET;
		#endif
		}

		rx = free_sys_node(rtx, sys_list, sys_node, 1);
	}

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/*
  BEGIN {
     f = sys::open("/tmp/test.txt", sys::O_RDONLY);
     while (sys::read(f, x, 10) > 0) printf (@b"%s", x);
     sys::close(f);
  }
*/

static int fnc_open (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;

	hawk_int_t rx, oflags = 0, mode = DEFAULT_MODE;
	int fd, err;
#if defined(_WIN32)
	hawk_ooch_t* pstr;
#else
	hawk_bch_t* pstr;
#endif
	hawk_oow_t plen;
	hawk_val_t* a0;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;

	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &oflags) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}
	if ((hawk_intmax_t)oflags < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
	    (hawk_intmax_t)oflags > (hawk_intmax_t)HAWK_TYPE_MAX(int))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("open flags out of range"));
		goto done;
	}
	if (oflags < 0) oflags = O_RDONLY;
	if (hawk_rtx_getnargs(rtx) >= 3 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &mode) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}
	if (mode < 0) mode = DEFAULT_MODE;
	if (!is_sys_mode_valid(mode))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("file mode out of range"));
		goto done;
	}

#if defined(O_LARGEFILE)
	oflags |= O_LARGEFILE;
#endif
#if defined(_WIN32)
	/* Byte-oriented I/O and seek offsets must not undergo CRT translation. */
	oflags = (oflags & ~O_TEXT) | O_BINARY;
#endif

	a0 = hawk_rtx_getarg(rtx, 0);
#if defined(_WIN32)
	pstr = hawk_rtx_getvaloocstr(rtx, a0, &plen);
#else
	pstr = hawk_rtx_getvalbcstr(rtx, a0, &plen);
#endif
	if (pstr)
	{
#if defined(_WIN32)
		if (hawk_find_oochar_in_oochars(pstr, plen, '\0'))
#else
		if (hawk_find_bchar_in_bchars(pstr, plen, '\0'))
#endif
		{
#if defined(_WIN32)
			hawk_rtx_freevaloocstr(rtx, a0, pstr);
#else
			hawk_rtx_freevalbcstr(rtx, a0, pstr);
#endif
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("path contains '\\0'"));
			goto done;
		}
#if defined(_WIN32) && defined(HAWK_OOCH_IS_UCH)
		fd = _wopen(pstr, (int)oflags, (sys_mode_t)mode);
#else
		fd = open(pstr, (int)oflags, (sys_mode_t)mode);
#endif
		err = errno; /* path cleanup may change errno through the memory manager */
#if defined(_WIN32)
		hawk_rtx_freevaloocstr(rtx, a0, pstr);
#else
		hawk_rtx_freevalbcstr(rtx, a0, pstr);
#endif

		if (fd >= 0)
		{
			sys_node_t* new_node;

			new_node = new_sys_node_fd(rtx, sys_list, fd, 0);
			if (!new_node)
			{
				close(fd);
				goto fail;
			}
			rx = new_node->id;
			HAWK_ASSERT(rx >= 0);
		}
		else
		{
			errno = err;
			rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_T("unable to open"));
		}
	}
	else
	{
	fail:
		rx = copy_error_to_sys_list(rtx, sys_list);
	}

done:
	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/*
	a = sys::openfd(1);
	sys::write(a, @b"let me write something here\n");
	sys::close(a, sys::C_KEEPFD); ## set C_KEEPFD to release 1 without closing it.
	##sys::close(a);
	print "done\n";
*/

static int fnc_openfd (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	/* wrap a raw system file descriptor into the internal management node */

	sys_list_t* sys_list;
	hawk_int_t rx;
	hawk_int_t fd;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;

	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &fd) <= -1)
	{
	fail:
		rx = copy_error_to_sys_list(rtx, sys_list);
	}
	else if (fd >= 0 && fd <= HAWK_TYPE_MAX(int))
	{
		sys_node_t* sys_node;

		sys_node = new_sys_node_fd(rtx, sys_list, fd, SYS_NODE_DATA_FLAG_OPENFD);
		if (!sys_node) goto fail;

		rx = sys_node->id;
		HAWK_ASSERT(rx >= 0);
	}
	else
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("invalid file descriptor %jd"), (hawk_intmax_t)fd);
	}

	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}


/* sys::read(sck, buf[, limit, [, delim]]);
 *
 * [NOTE]
 * If delim is specified, sys::read() may keep some residue data for subsequent calls.
 * sys::recvfrom() discards the residue data if it is called  after sys::read().
 */
static int fnc_read (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;
	hawk_int_t reqsize = 8192;
	hawk_bci_t delim = HAWK_BCI_EOF;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE | SYS_NODE_DATA_TYPE_SCK, &rx);

	if (sys_node)
	{
		hawk_oow_t nargs = hawk_rtx_getnargs(rtx);

		if (nargs >= 3 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &reqsize) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
		if (reqsize <= 0) reqsize = 8192;
		if (reqsize > HAWK_INT_MAX) reqsize = HAWK_INT_MAX;
	#if defined(_WIN32)
		/* both CRT file reads and Winsock reads have narrower count arguments. */
		if (reqsize > HAWK_TYPE_MAX(int)) reqsize = HAWK_TYPE_MAX(int);
	#endif

		if (reqsize > sys_node->ctx.u.file.readbuf_capa)
		{
			hawk_bch_t* tmp = hawk_rtx_reallocmem(rtx, sys_node->ctx.u.file.readbuf, reqsize);
			if (HAWK_UNLIKELY(!tmp))
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				goto done;
			}
			sys_node->ctx.u.file.readbuf = tmp;
			sys_node->ctx.u.file.readbuf_capa = reqsize;
		}

		if (nargs >= 4)
		{
			hawk_bch_t* str;
			hawk_oow_t len;
			hawk_val_t* a3 = hawk_rtx_getarg(rtx, 3);

			str = hawk_rtx_getvalbcstr(rtx, a3, &len);
			if (!str)
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				goto done;
			}

			if (len >= 1) delim = (hawk_bchu_t)str[0];
			hawk_rtx_freevalbcstr(rtx, a3, str);
		}

		if (sys_node->ctx.u.file.readbuf_len > 0)
		{
			hawk_int_t i;

			/* return buffered data without waiting for more input if no delimiter is specified */
			if (delim == HAWK_BCI_EOF) goto make_val_0;

			/* search the residue data for the delimiter */
			for (i = 0; i < sys_node->ctx.u.file.readbuf_len && i < reqsize; i++)
			{
				if ((hawk_bchu_t)sys_node->ctx.u.file.readbuf[i] == delim)
				{
					/* the residue data contains the delimiter */
					rx = i + 1;
					goto make_val_1;
				}
			}
		}

		/* check the residue data is bigger than the maximum data size requested */
		if (sys_node->ctx.u.file.readbuf_len >= reqsize) goto make_val_0;

		/* invoke the read system call */
	#if defined(_WIN32)
		if (sys_node->ctx.type == SYS_NODE_DATA_TYPE_SCK)
		{
			hawk_oow_t size = reqsize - sys_node->ctx.u.file.readbuf_len;
			if (size > HAWK_TYPE_MAX(int)) size = HAWK_TYPE_MAX(int);
			rx = recv(SYS_NODE_SOCKET(sys_node), &sys_node->ctx.u.file.readbuf[sys_node->ctx.u.file.readbuf_len], (int)size, 0);
		}
		else
		{
			rx = read(sys_node->ctx.u.file.fd, &sys_node->ctx.u.file.readbuf[sys_node->ctx.u.file.readbuf_len], reqsize - sys_node->ctx.u.file.readbuf_len);
		}
	#else
		rx = read(sys_node->ctx.u.file.fd, &sys_node->ctx.u.file.readbuf[sys_node->ctx.u.file.readbuf_len], reqsize - sys_node->ctx.u.file.readbuf_len);
	#endif
		if (rx <= 0)
		{
			if (rx == 0 && sys_node->ctx.u.file.readbuf_len > 0) goto make_val_0;
			if (rx <= -1)
			{
			#if defined(_WIN32)
				if (sys_node->ctx.type == SYS_NODE_DATA_TYPE_SCK)
					rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_T("unable to read"));
				else
					rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_T("unable to read"));
			#else
				rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_T("unable to read"));
			#endif
			}
			goto done;
		}
		else
		{
			hawk_val_t* sv;
			int x;

			sys_node->ctx.u.file.readbuf_len += rx;

		make_val_0:
			/* determine the data size to return */
			rx = reqsize <= sys_node->ctx.u.file.readbuf_len? reqsize: sys_node->ctx.u.file.readbuf_len;
			if (delim != HAWK_BCI_EOF)
			{
				/* if the delimiter is specified, check if the data size can be shortened
				 * by finding the delimiter */
				hawk_int_t i;
				for (i = 0; i < rx; i++)
				{
					if ((hawk_bchu_t)sys_node->ctx.u.file.readbuf[i] == delim)
					{
						rx = i + 1;
						break;
					}
				}
			}

		make_val_1:
			sv = hawk_rtx_makembsvalwithbchars(rtx, sys_node->ctx.u.file.readbuf, rx);
			if (!sv)
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				goto done;
			}

			hawk_rtx_refupval_inline(rtx, sv);
			x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), sv);
			hawk_rtx_refdownval_inline(rtx, sv);
			if (x <= -1)
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				goto done;
			}

			/* consume buffered data only after assigning it successfully */
			if (rx < sys_node->ctx.u.file.readbuf_len)
			{
				HAWK_MEMMOVE(&sys_node->ctx.u.file.readbuf[0], &sys_node->ctx.u.file.readbuf[rx],
				             (sys_node->ctx.u.file.readbuf_len - rx) * HAWK_SIZEOF(hawk_bch_t));
				sys_node->ctx.u.file.readbuf_len -= rx;
			}
			else sys_node->ctx.u.file.readbuf_len = 0;
		}
	}

done:
	/* the value in 'rx' never exceeds HAWK_INT_MAX as 'reqsize' has been limited to
	 * it before the call to 'read'. so it's safe not to check the result of hawk_rtx_makeintval_inline() */
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_write (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;
	hawk_val_t* retv;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE | SYS_NODE_DATA_TYPE_SCK, &rx);

	if (sys_node)
	{
		hawk_oow_t nargs = hawk_rtx_getnargs(rtx);
		hawk_bch_t* dptr;
		hawk_oow_t dlen;
		hawk_int_t startpos = 0, maxlen = HAWK_TYPE_MAX(hawk_int_t);
		hawk_val_t* a1;

		if (nargs >= 3 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &startpos) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
		if (startpos < 0) startpos = 0;
		else if (startpos > 0) startpos--; /* this position is 1-based */

		if (nargs >= 4 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 3), &maxlen) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
		if (maxlen < 0) maxlen = 0;

		a1 = hawk_rtx_getarg(rtx, 1);
		dptr = hawk_rtx_getvalbcstr(rtx, a1, &dlen);
		if (dptr)
		{
			if (startpos >= dlen) startpos = dlen;
			dlen -= startpos;
			if (dlen > maxlen) dlen = maxlen;

		#if defined(_WIN32)
			if (sys_node->ctx.type == SYS_NODE_DATA_TYPE_SCK)
			{
				if (dlen > HAWK_TYPE_MAX(int)) dlen = HAWK_TYPE_MAX(int);
				rx = send(SYS_NODE_SOCKET(sys_node), &dptr[startpos], (int)dlen, 0);
				if (rx <= -1) rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_T("unable to write"));
			}
			else
		#endif
			{
			#if defined(_WIN32)
				if (dlen > HAWK_TYPE_MAX(int)) dlen = HAWK_TYPE_MAX(int);
			#endif
				rx = write(sys_node->ctx.u.file.fd, &dptr[startpos], dlen);
				if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_T("unable to write"));
			}
			hawk_rtx_freevalbcstr(rtx, a1, dptr);
		}
		else
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
		}
	}

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1; /* hard failure. unable to make a return value */
	hawk_rtx_setretval(rtx, retv);
	return 0;
}

/* ------------------------------------------------------------------------ */

/*
	a = sys::open("/etc/inittab", sys::O_RDONLY);
	x = sys::open("/etc/fstab", sys::O_RDONLY);

	b = sys::dup(a);
	sys::close(a);

	while (sys::read(b, abc, 100) > 0) printf (@b"%s", abc);

	print "-------------------------------";

	c = sys::dup(x, b, sys::O_CLOEXEC);
	## assertion: b == c
	sys::close(x);

	while (sys::read(c, abc, 100) > 0) printf (@b"%s", abc);
	sys::close(c);
*/

static int fnc_dup (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node, * sys_node2 = HAWK_NULL;
	hawk_int_t rx;
	hawk_int_t oflags = 0;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE | SYS_NODE_DATA_TYPE_SCK, &rx);

	if (sys_node)
	{
		hawk_oow_t nargs = hawk_rtx_getnargs(rtx);
		int fd;

	#if defined(_WIN32)
		if (sys_node->ctx.type == SYS_NODE_DATA_TYPE_SCK)
		{
			WSAPROTOCOL_INFOA info;
			sys_socket_t sck;
			sys_node_t* new_node;

			if (nargs >= 2)
			{
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_T("socket duplication onto an existing descriptor is not supported"));
				goto done;
			}
			if (WSADuplicateSocketA(SYS_NODE_SOCKET(sys_node), GetCurrentProcessId(), &info) != 0)
			{
				rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_NULL);
				goto done;
			}
			sck = WSASocketA(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0, WSA_FLAG_OVERLAPPED);
			if (sck == SYS_INVALID_SOCKET)
			{
				rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_NULL);
				goto done;
			}
			new_node = new_sys_node_sck(rtx, sys_list, sck);
			if (!new_node)
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				close_sys_socket(sck);
			}
			else rx = new_node->id;
			goto done;
		}
	#endif

		if (nargs >= 2)
		{
			sys_node2 = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 1), SYS_NODE_DATA_TYPE_FILE, &rx);
			if (!sys_node2) goto done;

			if (nargs >= 3 &&
			    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &oflags) <= -1)
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				goto done;
			}

			if ((hawk_intmax_t)oflags < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
			    (hawk_intmax_t)oflags > (hawk_intmax_t)HAWK_TYPE_MAX(int))
			{
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("duplication flags out of range"));
				goto done;
			}
			if (oflags < 0) oflags = 0;

		#if !defined(HAVE_DUP3)
			{
				int supported_flags = 0;

			#if defined(O_CLOEXEC) && defined(FD_CLOEXEC)
				supported_flags |= O_CLOEXEC;
			#endif

				if ((int)oflags & ~supported_flags)
				{
					rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("unsupported duplication flags"));
					goto done;
				}
			}
		#endif

			if (sys_node->ctx.u.file.fd == sys_node2->ctx.u.file.fd)
			{
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_EPERM, HAWK_T("same descriptor"));
				goto done;
			}
		}

		if (sys_node2)
		{
			/* leave all watches and buffers intact if duplication fails. */
		#if defined(HAVE_DUP3)
			fd = dup3(sys_node->ctx.u.file.fd, sys_node2->ctx.u.file.fd, (int)oflags);
		#else
			fd = dup2(sys_node->ctx.u.file.fd, sys_node2->ctx.u.file.fd);
		#endif
			if (fd >= 0)
			{
				/* dup2 has already replaced the target, even if flag setup fails. */
				replace_sys_fd(rtx, sys_list, sys_node2, sys_node->ctx.type);
		#if defined(HAVE_DUP3)
				/* nothing extra for dup3 */
		#else
				if (oflags)
				{
					int xflags;
				#if defined(O_CLOEXEC) && defined(FD_CLOEXEC)
					if (oflags & O_CLOEXEC)
					{
						xflags = fcntl(fd, F_GETFD);
						if (xflags <= -1 || fcntl(fd, F_SETFD, xflags | FD_CLOEXEC) <= -1)
						{
							rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_T("unable to set close-on-exec after duplication"));
							goto done;
						}
					}
				#endif
				#if defined(O_NONBLOCK)
					/*if (oflags & O_NONBLOCK)
					{
						xflags = fcntl(fd, F_GETFL);
						if (xflags >= 0) fcntl(fd, F_SETFL, xflags | O_NONBLOCK);
					} dup3() doesn't seem to support NONBLOCK. */
				#endif
				}
		#endif
				rx = sys_node2->id;
			}
			else
			{
				/* duplication failure */
				rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
			}
		}
		else
		{
			fd = dup(sys_node->ctx.u.file.fd);
			if (fd >= 0)
			{
				sys_node_t* new_node;

				new_node = new_sys_node_fd(rtx, sys_list, fd, 0);
				if (new_node)
				{
					new_node->ctx.type = sys_node->ctx.type;
					rx = new_node->id;
				}
				else
				{
					close(fd);
					rx = copy_error_to_sys_list(rtx, sys_list);
				}
			}
			else
			{
				rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
			}
		}
	}

done:
	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx)); /* assume a file descriptor never gets larger than HAWK_INT_MAX */
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}


static int fnc_fcntl (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;
	hawk_val_t* retv;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE | SYS_NODE_DATA_TYPE_SCK, &rx);
	if (sys_node)
	{
#if defined(F_GETFD) && defined(F_GETFL) && defined(F_SETFD) && defined(F_SETFL)
		hawk_int_t  cmd;

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &cmd) <= -1)
		{
		fail:
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		switch (cmd)
		{
			case F_GETFD:
			case F_GETFL:
			{
				rx = fcntl(sys_node->ctx.u.file.fd, (int)cmd, 0);
				if (rx <= -1)
				{
					rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
					goto done;
				}
				break;
			}

			case F_SETFD:
			case F_SETFL:
			{
				hawk_int_t v = 0;
				if (hawk_rtx_getnargs(rtx) >= 3 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &v) <= -1) goto fail;
				if ((hawk_intmax_t)v < (hawk_intmax_t)HAWK_TYPE_MIN(int) || (hawk_intmax_t)v > (hawk_intmax_t)HAWK_TYPE_MAX(int))
				{
					rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("file control flags out of range"));
					goto done;
				}
				rx = fcntl(sys_node->ctx.u.file.fd, (int)cmd, (int)v);
				if (rx <= -1)
				{
					rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
					goto done;
				}
				break;
			}

			default:
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
				break;
		}
#else
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_NULL);
#endif
	}

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1; /* hard failure. unable to make a return value */

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

/*
  BEGIN {
        f1 = sys::open("/tmp/x", sys::O_RDWR | sys::O_CREAT | sys::O_TRUNC, 0644);
        if (sys::flock(f1, sys::FLOCK_WRITE | sys::FLOCK_GET, 0, 0, sys::SEEK_SET, pid) != sys::FLOCK_UNLOCK) print "locked by", pid;
        sys::flock(f1, sys::FLOCK_WRITE | sys::FLOCK_WAIT, 0, 0, sys::SEEK_SET);
        sys::sleep(ARGV[1]);
        sys::flock(f1, sys::FLOCK_UNLOCK | sys::FLOCK_WAIT, 0, 0, sys::SEEK_SET);
        sys::sleep(ARGV[1]);
        sys::close(f1);
 }
 */
static int fnc_flock (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;
	hawk_val_t* retv;

#if defined(F_RDLCK) && defined(F_WRLCK) && defined(F_UNLCK) && defined(F_GETLK) && defined(F_SETLKW) && defined(F_SETLK)
	HAWK_STATIC_ASSERT(FLOCK_GET != F_RDLCK);
	HAWK_STATIC_ASSERT(FLOCK_GET != F_WRLCK);
	HAWK_STATIC_ASSERT(FLOCK_GET != F_UNLCK);
	HAWK_STATIC_ASSERT(FLOCK_WAIT != F_RDLCK);
	HAWK_STATIC_ASSERT(FLOCK_WAIT != F_WRLCK);
	HAWK_STATIC_ASSERT(FLOCK_WAIT != F_UNLCK);

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (sys_node)
	{
		hawk_int_t type, start, len, whence;
		int wait, get;
		struct flock fl;

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &type) <= -1 ||
		    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &start) <= -1 ||
		    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 3), &len) <= -1 ||
		    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 4), &whence) <= -1)
		{
		fail:
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		wait = !!(type & FLOCK_WAIT);
		get = !!(type & FLOCK_GET);
		type &= ~(FLOCK_WAIT | FLOCK_GET);
		if ((type != F_RDLCK && type != F_WRLCK && type != F_UNLCK) ||
		    (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) ||
		    (hawk_intmax_t)start < (hawk_intmax_t)HAWK_TYPE_MIN(off_t) ||
		    (hawk_intmax_t)start > (hawk_intmax_t)HAWK_TYPE_MAX(off_t) ||
		    (hawk_intmax_t)len < (hawk_intmax_t)HAWK_TYPE_MIN(off_t) ||
		    (hawk_intmax_t)len > (hawk_intmax_t)HAWK_TYPE_MAX(off_t))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("invalid file lock type, origin, or range"));
			goto done;
		}

		HAWK_MEMSET(&fl, 0, HAWK_SIZEOF(fl));
		fl.l_type = type;
		fl.l_whence = whence;
		fl.l_start = start;
		fl.l_len = len;

		rx = fcntl(sys_node->ctx.u.file.fd, (get? F_GETLK: (wait? F_SETLKW: F_SETLK)), &fl);
		if (rx <= -1)
		{
			rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
			goto done;
		}

		if (get)
		{
			if (hawk_rtx_getnargs(rtx) >= 6)
			{
				hawk_val_t* sv;
				int x;

				sv = hawk_rtx_makeintval_inline(rtx, fl.l_pid);
				if (!sv) goto fail;

				hawk_rtx_refupval_inline(rtx, sv);
				x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 5), sv);
				hawk_rtx_refdownval_inline(rtx, sv);
				if (x <= -1) goto fail;
			}

			rx = fl.l_type; /* for get, it returns the lock type */
		}
	}
#else
	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_NULL);
#endif

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1; /* hard failure. unable to make a return value */

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_fseek (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi) /* this is actually lseek */
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;
	hawk_val_t* retv;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (sys_node)
	{
		hawk_int_t offset, whence;
	#if defined(_WIN32)
		hawk_int64_t pos;
	#else
		off_t pos;
	#endif
		hawk_intmax_t maxint = (hawk_intmax_t)(HAWK_TYPE_MAX(hawk_uint_t) >> 1);
		hawk_intmax_t maxoff = (hawk_intmax_t)(((hawk_uintmax_t)1 << (HAWK_BITSOF(pos) - 1)) - 1);

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &offset) <= -1 ||
		    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &whence) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		if ((hawk_intmax_t)whence < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
		    (hawk_intmax_t)whence > (hawk_intmax_t)HAWK_TYPE_MAX(int))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("seek origin out of range - %jd"), (hawk_intmax_t)whence);
			goto done;
		}

		if (whence == SEEK_CUR)
		{
			/* the descriptor is ahead of the caller by the unread buffered bytes. */
			if (offset < -(hawk_int_t)(HAWK_TYPE_MAX(hawk_uint_t) >> 1) - 1 + (hawk_int_t)sys_node->ctx.u.file.readbuf_len)
			{
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("seek offset too small"));
				goto done;
			}
			offset -= (hawk_int_t)sys_node->ctx.u.file.readbuf_len;
		}

		if ((hawk_intmax_t)offset < -maxoff - 1 || (hawk_intmax_t)offset > maxoff)
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("seek offset out of range"));
			goto done;
		}
	#if defined(_WIN32)
		pos = _lseeki64(sys_node->ctx.u.file.fd, offset, (int)whence);
	#else
		pos = lseek(sys_node->ctx.u.file.fd, offset, (int)whence);
	#endif
		if (pos <= -1)
		{
			rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
			goto done;
		}
		sys_node->ctx.u.file.readbuf_len = 0; /* discard residue data after moving the file pointer */
		if ((hawk_intmax_t)pos > maxint)
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("seek position out of range"));
			goto done;
		}
		rx = (hawk_int_t)pos;
	}

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1; /* hard failure. unable to make a return value */

	hawk_rtx_setretval(rtx, retv);
	return 0;
}


/*
 BEGIN {
     if (sys::tcgetattr(sys::openfd(1), a) <= -1) print sys::errmsg();
     for (i in a) print i, a[i];
 }
*/
static int fnc_tcgetattr (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi) /* this is actually lseek */
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;
	hawk_val_t* retv;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (sys_node)
	{
#if defined(ENABLE_TERMIOS)
		struct termios t;
		hawk_val_map_data_t md[5];
		hawk_bcs_t c_cc;
		hawk_val_t* tmp;
		int x;

		rx = tcgetattr(sys_node->ctx.u.file.fd, &t);
		if (rx <= -1)
		{
			rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
			goto done;
		}

		/* make a map value containg configuration */
		HAWK_MEMSET(md, 0, HAWK_SIZEOF(md));

		md[0].key.ptr = HAWK_T("iflag");
		md[0].key.len = 5;
		md[0].type = HAWK_VAL_MAP_DATA_INT;
		md[0].type_size = HAWK_SIZEOF(t.c_iflag);
		md[0].vptr = &t.c_iflag;

		md[1].key.ptr = HAWK_T("oflag");
		md[1].key.len = 5;
		md[1].type = HAWK_VAL_MAP_DATA_INT;
		md[1].type_size = HAWK_SIZEOF(t.c_oflag);
		md[1].vptr = &t.c_oflag;

		md[2].key.ptr = HAWK_T("cflag");
		md[2].key.len = 5;
		md[2].type = HAWK_VAL_MAP_DATA_INT;
		md[2].type_size = HAWK_SIZEOF(t.c_cflag);
		md[2].vptr = &t.c_cflag;

		md[3].key.ptr = HAWK_T("lflag");
		md[3].key.len = 5;
		md[3].type = HAWK_VAL_MAP_DATA_INT;
		md[3].type_size = HAWK_SIZEOF(t.c_lflag);
		md[3].vptr = &t.c_lflag;

		md[4].key.ptr = HAWK_T("cc");
		md[4].key.len = 2;
		md[4].type = HAWK_VAL_MAP_DATA_BCS;
		md[4].vptr = &c_cc;
		c_cc.ptr = (hawk_bch_t*)t.c_cc;
		c_cc.len = HAWK_COUNTOF(t.c_cc);

		tmp = hawk_rtx_makemapvalwithdata(rtx, md, HAWK_COUNTOF(md));
		if (HAWK_UNLIKELY(!tmp)) goto fail;

		hawk_rtx_refupval_inline(rtx, tmp);
		x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), tmp);
		hawk_rtx_refdownval_inline(rtx, tmp);
		if (x <= -1)
		{
		fail:
			rx = copy_error_to_sys_list(rtx, sys_list);
		}
#else
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_NULL);
#endif
	}

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1; /* hard failure. unable to make a return value */

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

/*
BEGIN {
        IN = sys::openfd(0);
        ##OUT = sys::openfd(1);
        sys::tcgetattr(IN, a);
        a["lflag"] &= ~sys::TC_LFLAG_ECHO;
        sys::tcsetattr(IN, 0, a);
        printf ("Password:");
        ##sys::write (OUT, @b"Password:");
        getline x;
        a["lflag"] |= sys::TC_LFLAG_ECHO;
        sys::tcsetattr(IN, 0, a);
        printf "\nYour input is [%s]\n", x;
}
*/
static int fnc_tcsetattr (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi) /* this is actually lseek */
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;
	hawk_val_t* retv;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (sys_node)
	{
#if defined(ENABLE_TERMIOS)
		struct termios t;
		hawk_map_itr_t itr;
		hawk_map_pair_t* pair;
		hawk_val_t* a2;
		hawk_int_t action, flag;

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &action) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
		if ((hawk_intmax_t)action < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
		    (hawk_intmax_t)action > (hawk_intmax_t)HAWK_TYPE_MAX(int))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("terminal action out of range"));
			goto done;
		}

		a2 = hawk_rtx_getarg(rtx, 2);
		if (HAWK_RTX_GETVALTYPE(rtx, a2) != HAWK_VAL_MAP)
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

		/* i call this to keep the old value for the fields not present in the given attribute map */
		rx = tcgetattr(sys_node->ctx.u.file.fd, &t);
		if (rx <= -1) goto fail_with_errno;

		hawk_init_map_itr (&itr, 0);
		pair = hawk_map_getfirstpair(((hawk_val_map_t*)a2)->map, &itr);
		while (pair)
		{
			if (hawk_comp_oochars_bcstr(HAWK_MAP_KPTR(pair), HAWK_MAP_KLEN(pair), "cc", 0) == 0)
			{
				hawk_bch_t* ptr;
				hawk_oow_t len;

				ptr = hawk_rtx_getvalbcstr(rtx, HAWK_MAP_VPTR(pair), &len);
				if (!ptr)
				{
					rx = copy_error_to_sys_list(rtx, sys_list);
					goto done;
				}

				if (len >= HAWK_COUNTOF(t.c_cc)) len = HAWK_COUNTOF(t.c_cc);
				HAWK_MEMCPY(t.c_cc, ptr, len);
				hawk_rtx_freevalbcstr(rtx, HAWK_MAP_VPTR(pair), ptr);
			}
			else
			{
				tcflag_t* field = HAWK_NULL;

				if (hawk_rtx_valtoint_inline(rtx, HAWK_MAP_VPTR(pair), &flag) <= -1)
				{
					rx = copy_error_to_sys_list(rtx, sys_list);
					goto done;
				}

				if (hawk_comp_oochars_bcstr(HAWK_MAP_KPTR(pair), HAWK_MAP_KLEN(pair), "iflag", 0) == 0)
				{
					field = &t.c_iflag;
				}
				else if (hawk_comp_oochars_bcstr(HAWK_MAP_KPTR(pair), HAWK_MAP_KLEN(pair), "oflag", 0) == 0)
				{
					field = &t.c_oflag;
				}
				else if (hawk_comp_oochars_bcstr(HAWK_MAP_KPTR(pair), HAWK_MAP_KLEN(pair), "cflag", 0) == 0)
				{
					field = &t.c_cflag;
				}
				else if (hawk_comp_oochars_bcstr(HAWK_MAP_KPTR(pair), HAWK_MAP_KLEN(pair), "lflag", 0) == 0)
				{
					field = &t.c_lflag;
				}
				if (field)
				{
					/* Retain same-width signed bit patterns returned by tcgetattr(). */
					if ((HAWK_SIZEOF(hawk_int_t) > HAWK_SIZEOF(tcflag_t) && flag < 0) ||
					    (flag >= 0 && (hawk_uintmax_t)flag > (hawk_uintmax_t)HAWK_TYPE_MAX(tcflag_t)))
					{
						rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("terminal flags out of range"));
						goto done;
					}
					*field = (tcflag_t)flag;
				}
			}


			pair = hawk_map_getnextpair(((hawk_val_map_t*)a2)->map, &itr);
		}

		rx = tcsetattr(sys_node->ctx.u.file.fd, (int)action, &t);
		if (rx <= -1)
		{
		fail_with_errno:
			rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
			goto done;
		}
		/* TCSAFLUSH discards unread input, including this wrapper's residue. */
		if (action == TCSAFLUSH) sys_node->ctx.u.file.readbuf_len = 0;
#else
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_NULL);
#endif
	}

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1; /* hard failure. unable to make a return value */

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

/*
BEGIN {
        IN = sys::openfd(0);
        sys::tcgetattr(IN, a);
        sys::tcsetraw(IN);
        sys::read(IN, x, 1);
        sys::tcsetattr(IN, 0, a);
        print x;
}
*/
/*TODO: tcsetsane, tcsetcooked, etc that stty supports */
static int fnc_tcsetraw (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;
	hawk_val_t* retv;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (sys_node)
	{
#if defined(ENABLE_TERMIOS)
		struct termios t;

		rx = tcgetattr(sys_node->ctx.u.file.fd, &t);
		if (rx <= -1) goto fail_with_errno;

		t.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
		t.c_oflag &= ~(OPOST);
		t.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
		t.c_cflag &= ~(CSIZE | PARENB);
		t.c_cflag |= CS8;
		t.c_cc[VMIN] = 1;
		t.c_cc[VTIME] = 0;

		rx = tcsetattr(sys_node->ctx.u.file.fd, TCSANOW, &t);
		if (rx <= -1)
		{
		fail_with_errno:
			rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
			goto done;
		}
#else
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_NULL);
#endif
	}

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1; /* hard failure. unable to make a return value */

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_tcflush (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;
	hawk_val_t* retv;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (sys_node)
	{
#if defined(ENABLE_TERMIOS)
		hawk_int_t qs;

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &qs) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		if ((hawk_intmax_t)qs < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
		    (hawk_intmax_t)qs > (hawk_intmax_t)HAWK_TYPE_MAX(int))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("terminal queue selector out of range"));
			goto done;
		}

		rx = tcflush(sys_node->ctx.u.file.fd, (int)qs);
		if (rx <= -1)
		{
			rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
			goto done;
		}
		/* the OS cannot flush bytes already held in hawk's read buffer. */
		if (qs == TCIFLUSH || qs == TCIOFLUSH) sys_node->ctx.u.file.readbuf_len = 0;
#else
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_NULL);
#endif
	}

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1; /* hard failure. unable to make a return value */

	hawk_rtx_setretval(rtx, retv);
	return 0;
}
/* ------------------------------------------------------------------------ */

/*
	##if (sys::pipe(p0, p1) <= -1)
	if (sys::pipe(p0, p1, sys::O_NONBLOCK | sys::O_CLOEXEC) <= -1)
	{
		 print "pipe error";
		 return -1;
	}
	a = sys::fork();
	if (a <= -1)
	{
		print "fork error";
		sys::close(p0);
		sys::close(p1);
	}
	else if (a == 0)
	{
		## child
		printf ("child.... %d %d %d\n", sys::getpid(), p0, p1);
		sys::close(p1);
		while (1)
		{
			n = sys::read(p0, k, 3);
			if (n <= 0)
			{
				if (n == sys::RC_EAGAIN) continue; ## nonblock but data not available
				if (n != 0) print "ERROR: " sys::errmsg();
				break;
			}
			print k;
		}
		sys::close(p0);
	}
	else
	{
		## parent
		printf ("parent.... %d %d %d\n", sys::getpid(), p0, p1);
		sys::close(p0);
		sys::write(p1, @b"hello");
		sys::write(p1, @b"world");
		sys::close(p1);
		sys::wait(a);
	}##if (sys::pipe(p0, p1) <= -1)
	if (sys::pipe(p0, p1, sys::O_NONBLOCK | sys::O_CLOEXEC) <= -1)
	{
		 print "pipe error";
		 return -1;
	}
	a = sys::fork();
	if (a <= -1)
	{
		print "fork error";
		sys::close(p0);
		sys::close(p1);
	}
	else if (a == 0)
	{
		## child
		printf ("child.... %d %d %d\n", sys::getpid(), p0, p1);
		sys::close(p1);
		while (1)
		{
			n = sys::read (p0, k, 3);
			if (n <= 0)
			{
				if (n == sys::RC_EAGAIN) continue; ## nonblock but data not available
				if (n != 0) print "ERROR: " sys::errmsg();
				break;
			}
			print k;
		}
		sys::close(p0);
	}
	else
	{
		## parent
		printf ("parent.... %d %d %d\n", sys::getpid(), p0, p1);
		sys::close(p0);
		sys::write(p1, @b"hello");
		sys::write(p1, @b"world");
		sys::close(p1);
		sys::wait(a);
	}
*/

static int return_sys_int (hawk_rtx_t* rtx, hawk_int_t rx)
{
	hawk_val_t* retv;

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (HAWK_UNLIKELY(!retv)) return -1;
	hawk_rtx_setretval(rtx, retv);
	return 0;
}

#if defined(ENABLE_TERMIOS)
static int get_terminal_name (hawk_rtx_t* rtx, int fd, int slave, hawk_bch_t** name)
{
	hawk_bch_t* buf;
	hawk_oow_t capa = 128;
	int err;
#if defined(HAVE_PTSNAME_R) || (defined(HAVE_TTYNAME_R) && !defined(HAVE_TTYNAME_R_RETURNS_POINTER))
	int n;
#endif

	*name = HAWK_NULL;
	for (;;)
	{
		buf = hawk_rtx_allocmem(rtx, capa);
		if (!buf) return -1;
		if (slave)
		{
		#if defined(HAVE_PTSNAME_R)
			errno = 0;
			n = ptsname_r(fd, buf, capa);
			err = n <= -1? (errno? errno: EIO): n;
		#elif defined(HAVE_PTSNAME)
			hawk_bch_t* ptr;

			ptr = ptsname(fd);
			if (ptr)
			{
				err = hawk_count_bcstr(ptr) >= capa? ERANGE: 0;
				if (err == 0) hawk_copy_bcstr(buf, capa, ptr);
			}
			else err = errno? errno: EINVAL;
		#else
			hawk_rtx_freemem(rtx, buf);
			hawk_rtx_seterrnum(rtx, HAWK_NULL, HAWK_ENOIMPL);
			return -1;
		#endif
		}
		else
		{
		#if defined(HAVE_TTYNAME_R)
			errno = 0;
		#if defined(HAVE_TTYNAME_R_RETURNS_POINTER)
			/* legacy macosx uses a pointer return, not the posix error code. */
			err = ttyname_r(fd, buf, capa)? 0: (errno? errno: EIO);
		#else
			n = ttyname_r(fd, buf, capa);
			err = n <= -1? (errno? errno: EIO): n;
		#endif
		#elif defined(HAVE_TTYNAME)
			hawk_bch_t* ptr;

			ptr = ttyname(fd);
			if (ptr)
			{
				err = hawk_count_bcstr(ptr) >= capa? ERANGE: 0;
				if (err == 0) hawk_copy_bcstr(buf, capa, ptr);
			}
			else err = errno? errno: EINVAL;
		#else
			hawk_rtx_freemem(rtx, buf);
			hawk_rtx_seterrnum(rtx, HAWK_NULL, HAWK_ENOIMPL);
			return -1;
		#endif
		}

		if (err == 0)
		{
			*name = buf;
			return 0;
		}
		hawk_rtx_freemem(rtx, buf);
		if (err != ERANGE)
		{
			hawk_rtx_seterrbfmt(rtx, HAWK_NULL, hawk_errno_to_errnum(err),
				"unable to get %s name - errno %d", slave? "PTY slave": "terminal", err);
			return -1;
		}
		if (capa > HAWK_TYPE_MAX(hawk_oow_t) / 2)
		{
			hawk_rtx_seterrnum(rtx, HAWK_NULL, HAWK_ENOMEM);
			return -1;
		}
		capa *= 2;
	}
}
#endif

static int fnc_openpt (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* list = rtx_to_sys_list(rtx, fi);
	hawk_int_t rx, flags;

	if (HAWK_UNLIKELY(!list)) return -1;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &flags) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, list);
		goto done;
	}
	if (flags < 0 || (hawk_uintmax_t)flags > HAWK_TYPE_MAX(int))
	{
		rx = set_error_on_sys_list(rtx, list, HAWK_EINVAL, HAWK_T("PTY open flags out of range"));
		goto done;
	}

#if defined(ENABLE_TERMIOS) && defined(HAVE_POSIX_OPENPT)
	{
		int fd;
		sys_node_t* node;

		fd = posix_openpt((int)flags);
		if (fd <= -1)
		{
			rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to open PTY master"));
			goto done;
		}
		node = new_sys_node_fd(rtx, list, fd, 0);
		if (!node)
		{
			rx = copy_error_to_sys_list(rtx, list);
			close(fd);
			goto done;
		}
		rx = node->id;
	}
#else
	rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("PTY master opening is unavailable"));
#endif

done:
	return return_sys_int(rtx, rx);
}

static int fnc_openpty (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* list = rtx_to_sys_list(rtx, fi);
	hawk_int_t rx;

#if defined(ENABLE_TERMIOS) && (defined(HAVE_OPENPTY) || \
    (defined(HAVE_POSIX_OPENPT) && defined(HAVE_GRANTPT) && defined(HAVE_UNLOCKPT)))
	int master = -1, slave = -1;
	sys_node_t* mnode = HAWK_NULL;
	sys_node_t* snode = HAWK_NULL;

	if (HAWK_UNLIKELY(!list)) return -1;
#if defined(HAVE_OPENPTY)
	if (openpty(&master, &slave, HAWK_NULL, HAWK_NULL, HAWK_NULL) <= -1) goto os_error;
#else
	{
		hawk_bch_t* name;
		int err;

		master = posix_openpt(O_RDWR | O_NOCTTY);
		if (master <= -1 || grantpt(master) <= -1 || unlockpt(master) <= -1) goto os_error;
		if (get_terminal_name(rtx, master, 1, &name) <= -1) goto error;
		slave = open(name, O_RDWR | O_NOCTTY);
		err = errno;
		hawk_rtx_freemem(rtx, name);
		if (slave <= -1)
		{
			errno = err;
			goto os_error;
		}
	}
#endif

	mnode = new_sys_node_fd(rtx, list, master, 0);
	if (!mnode) goto error;
	snode = new_sys_node_fd(rtx, list, slave, 0);
	if (!snode) goto error;
	if (set_sys_output_pair(rtx,
		(hawk_val_ref_t*)hawk_rtx_getarg(rtx, 0), mnode->id,
		(hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), snode->id) <= -1) goto error;
	rx = 0;
	goto done;

os_error:
	rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to create PTY pair"));
	goto cleanup;

error:
	rx = copy_error_to_sys_list(rtx, list);

cleanup:
	if (snode) free_sys_node(rtx, list, snode, 0);
	else if (slave >= 0) close(slave);
	if (mnode) free_sys_node(rtx, list, mnode, 0);
	else if (master >= 0) close(master);
#else
	if (HAWK_UNLIKELY(!list)) return -1;
	rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("PTY creation is unavailable"));
#endif

done:
	return return_sys_int(rtx, rx);
}

static int prepare_pty_slave (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi, int unlock)
{
	sys_list_t* list = rtx_to_sys_list(rtx, fi);
	sys_node_t* node;
	hawk_int_t rx;

	if (HAWK_UNLIKELY(!list)) return -1;
	node = get_sys_list_node_with_arg(rtx, list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (!node) goto done;
	if (node)
	{
#if defined(ENABLE_TERMIOS)
		if (unlock)
		{
		#if defined(HAVE_UNLOCKPT)
			rx = unlockpt(node->ctx.u.file.fd);
		#else
			rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("PTY unlocking is unavailable"));
			goto done;
		#endif
		}
		else
		{
		#if defined(HAVE_GRANTPT)
			rx = grantpt(node->ctx.u.file.fd);
		#else
			rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("PTY permission setup is unavailable"));
			goto done;
		#endif
		}
		if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to prepare PTY slave"));
#else
		rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("PTYs are unavailable"));
#endif
	}

done:
	return return_sys_int(rtx, rx);
}

static int fnc_grantpt (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	return prepare_pty_slave(rtx, fi, 0);
}

static int fnc_unlockpt (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	return prepare_pty_slave(rtx, fi, 1);
}

static int return_terminal_name (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi, int slave)
{
	sys_list_t* list = rtx_to_sys_list(rtx, fi);
	sys_node_t* node;
	hawk_int_t rx;

	if (HAWK_UNLIKELY(!list)) return -1;
	node = get_sys_list_node_with_arg(rtx, list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (node)
	{
#if defined(ENABLE_TERMIOS)
		hawk_bch_t* name;
		hawk_val_t* value;
		int n;

		if (get_terminal_name(rtx, node->ctx.u.file.fd, slave, &name) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, list);
			goto done;
		}
		value = hawk_rtx_makestrvalwithbcstr(rtx, name);
		hawk_rtx_freemem(rtx, name);
		if (!value)
		{
			rx = copy_error_to_sys_list(rtx, list);
			goto done;
		}
		hawk_rtx_refupval_inline(rtx, value);
		n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), value);
		hawk_rtx_refdownval_inline(rtx, value);
		rx = n <= -1? copy_error_to_sys_list(rtx, list): 0;
#else
		rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("terminal names are unavailable"));
#endif
	}

done:
	return return_sys_int(rtx, rx);
}

static int fnc_ptsname (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	return return_terminal_name(rtx, fi, 1);
}

static int fnc_ttyname (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	return return_terminal_name(rtx, fi, 0);
}

static int fnc_isatty (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* list = rtx_to_sys_list(rtx, fi);
	sys_node_t* node;
	hawk_int_t rx;

	if (HAWK_UNLIKELY(!list)) return -1;
	node = get_sys_list_node_with_arg(rtx, list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (node)
	{
		if (node->ctx.u.file.fd <= -1)
			return return_sys_int(rtx, set_error_on_sys_list(rtx, list, HAWK_EINVAL, HAWK_T("closed terminal descriptor")));
#if defined(HAVE_ISATTY) || defined(_WIN32)
		errno = 0;
		rx = !!isatty(node->ctx.u.file.fd);
		if (rx == 0 && errno == EBADF)
			rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("invalid terminal descriptor"));
#else
		rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("terminal detection is unavailable"));
#endif
	}
	return return_sys_int(rtx, rx);
}

static int fnc_tcgetpgrp (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* list = rtx_to_sys_list(rtx, fi);
	sys_node_t* node;
	hawk_int_t rx;

	if (HAWK_UNLIKELY(!list)) return -1;
	node = get_sys_list_node_with_arg(rtx, list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (node)
	{
#if defined(ENABLE_TERMIOS) && defined(HAVE_TCGETPGRP)
		rx = tcgetpgrp(node->ctx.u.file.fd);
		if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to get terminal process group"));
#else
		rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("terminal process groups are unavailable"));
#endif
	}
	return return_sys_int(rtx, rx);
}

static int fnc_tcsetpgrp (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* list = rtx_to_sys_list(rtx, fi);
	sys_node_t* node;
	hawk_int_t rx, pgid;

	if (HAWK_UNLIKELY(!list)) return -1;
	node = get_sys_list_node_with_arg(rtx, list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (!node) goto done;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &pgid) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, list);
		goto done;
	}
#if defined(ENABLE_TERMIOS) && defined(HAVE_TCSETPGRP)
	if (pgid <= 0 || (hawk_uintmax_t)pgid > HAWK_TYPE_MAX(pid_t))
		rx = set_error_on_sys_list(rtx, list, HAWK_EINVAL, HAWK_T("terminal process group out of range"));
	else
	{
		rx = tcsetpgrp(node->ctx.u.file.fd, (pid_t)pgid);
		if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to set terminal process group"));
	}
#else
	rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("terminal process groups are unavailable"));
#endif

done:
	return return_sys_int(rtx, rx);
}

static int fnc_tcgetwinsize (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* list = rtx_to_sys_list(rtx, fi);
	sys_node_t* node;
	hawk_int_t rx;

	if (HAWK_UNLIKELY(!list)) return -1;
	node = get_sys_list_node_with_arg(rtx, list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (node)
	{
#if defined(ENABLE_TERMIOS) && defined(TIOCGWINSZ)
		struct winsize ws;
		hawk_val_map_data_t md[4];
		hawk_val_t* value;
		int n;

		HAWK_MEMSET(&ws, 0, HAWK_SIZEOF(ws));
		if (ioctl(node->ctx.u.file.fd, TIOCGWINSZ, &ws) <= -1)
		{
			rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to get terminal size"));
			goto done;
		}
		HAWK_MEMSET(md, 0, HAWK_SIZEOF(md));
		md[0].key.ptr = HAWK_T("rows");
		md[0].key.len = 4;
		md[0].type = HAWK_VAL_MAP_DATA_INT;
		md[0].type_size = HAWK_SIZEOF(ws.ws_row);
		md[0].vptr = &ws.ws_row;
		md[1].key.ptr = HAWK_T("cols");
		md[1].key.len = 4;
		md[1].type = HAWK_VAL_MAP_DATA_INT;
		md[1].type_size = HAWK_SIZEOF(ws.ws_col);
		md[1].vptr = &ws.ws_col;
		md[2].key.ptr = HAWK_T("xpixels");
		md[2].key.len = 7;
		md[2].type = HAWK_VAL_MAP_DATA_INT;
		md[2].type_size = HAWK_SIZEOF(ws.ws_xpixel);
		md[2].vptr = &ws.ws_xpixel;
		md[3].key.ptr = HAWK_T("ypixels");
		md[3].key.len = 7;
		md[3].type = HAWK_VAL_MAP_DATA_INT;
		md[3].type_size = HAWK_SIZEOF(ws.ws_ypixel);
		md[3].vptr = &ws.ws_ypixel;
		value = hawk_rtx_makemapvalwithdata(rtx, md, HAWK_COUNTOF(md));
		if (!value)
		{
			rx = copy_error_to_sys_list(rtx, list);
			goto done;
		}
		hawk_rtx_refupval_inline(rtx, value);
		n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), value);
		hawk_rtx_refdownval_inline(rtx, value);
		rx = n <= -1? copy_error_to_sys_list(rtx, list): 0;
#else
		rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("terminal size retrieval is unavailable"));
#endif
	}

done:
	return return_sys_int(rtx, rx);
}

static int fnc_tcsetwinsize (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* list = rtx_to_sys_list(rtx, fi);
	sys_node_t* node;
	hawk_int_t rx;
	hawk_val_t* arg;

	if (HAWK_UNLIKELY(!list)) return -1;
	node = get_sys_list_node_with_arg(rtx, list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (!node) goto done;
	arg = hawk_rtx_getarg(rtx, 1);
	if (HAWK_RTX_GETVALTYPE(rtx, arg) != HAWK_VAL_MAP)
	{
		rx = set_error_on_sys_list(rtx, list, HAWK_EINVAL, HAWK_T("terminal size must be a map"));
		goto done;
	}

#if defined(ENABLE_TERMIOS) && defined(TIOCGWINSZ) && defined(TIOCSWINSZ)
	{
		struct winsize ws;
		hawk_map_itr_t itr;
		hawk_map_pair_t* pair;
		hawk_int_t num;

		HAWK_MEMSET(&ws, 0, HAWK_SIZEOF(ws));
		if (ioctl(node->ctx.u.file.fd, TIOCGWINSZ, &ws) <= -1) goto os_error;
		hawk_init_map_itr(&itr, 0);
		for (pair = hawk_map_getfirstpair(((hawk_val_map_t*)arg)->map, &itr); pair;
		     pair = hawk_map_getnextpair(((hawk_val_map_t*)arg)->map, &itr))
		{
			unsigned short* field;

			if (hawk_comp_oochars_bcstr(HAWK_MAP_KPTR(pair), HAWK_MAP_KLEN(pair), "rows", 0) == 0) field = &ws.ws_row;
			else if (hawk_comp_oochars_bcstr(HAWK_MAP_KPTR(pair), HAWK_MAP_KLEN(pair), "cols", 0) == 0) field = &ws.ws_col;
			else if (hawk_comp_oochars_bcstr(HAWK_MAP_KPTR(pair), HAWK_MAP_KLEN(pair), "xpixels", 0) == 0) field = &ws.ws_xpixel;
			else if (hawk_comp_oochars_bcstr(HAWK_MAP_KPTR(pair), HAWK_MAP_KLEN(pair), "ypixels", 0) == 0) field = &ws.ws_ypixel;
			else
			{
				rx = set_error_on_sys_list(rtx, list, HAWK_EINVAL, HAWK_T("unknown terminal size field - %.*js"),
					(int)HAWK_MAP_KLEN(pair), (hawk_ooch_t*)HAWK_MAP_KPTR(pair));
				goto done;
			}
			if (hawk_rtx_valtoint_inline(rtx, HAWK_MAP_VPTR(pair), &num) <= -1)
			{
				rx = copy_error_to_sys_list(rtx, list);
				goto done;
			}
			if (num < 0 || (hawk_uintmax_t)num > HAWK_TYPE_MAX(unsigned short))
			{
				rx = set_error_on_sys_list(rtx, list, HAWK_EINVAL, HAWK_T("terminal size field out of range"));
				goto done;
			}
			*field = (unsigned short)num;
		}
		rx = ioctl(node->ctx.u.file.fd, TIOCSWINSZ, &ws);
		if (rx <= -1)
		{
		os_error:
			rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to set terminal size"));
		}
	}
#else
	rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("terminal size setting is unavailable"));
#endif

done:
	return return_sys_int(rtx, rx);
}

static int fnc_login_tty (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* list = rtx_to_sys_list(rtx, fi);
	sys_node_t* node;
	hawk_int_t rx;

	if (HAWK_UNLIKELY(!list)) return -1;
	node = get_sys_list_node_with_arg(rtx, list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (node)
	{
#if defined(ENABLE_TERMIOS) && defined(HAVE_SETSID) && defined(TIOCSCTTY)
		struct termios t;
		int fd, target;
		hawk_oow_t i;

		/* Reject a non-terminal before changing this process's session. The
		 * spare descriptor also handles a slave originally opened as 0/1/2. */
		if (tcgetattr(node->ctx.u.file.fd, &t) <= -1) goto os_error;
		fd = fcntl(node->ctx.u.file.fd, F_DUPFD, 3);
		if (fd <= -1) goto os_error;
		if (setsid() <= -1 || ioctl(fd, TIOCSCTTY, 0) <= -1) goto close_spare;
		for (target = 0; target <= 2; target++)
		{
			if (dup2(fd, target) <= -1) goto close_spare;
			/* Existing openfd() wrappers now refer to the terminal. Discard
			 * their previous buffered input and mux registrations as for dup(). */
			for (i = 0; i < list->map.high; i++)
			{
				sys_node_t* other = list->map.tab[i];

				if (other && (other->ctx.type == SYS_NODE_DATA_TYPE_FILE || other->ctx.type == SYS_NODE_DATA_TYPE_SCK) &&
				    other->ctx.u.file.fd == target) replace_sys_fd_node(rtx, other, SYS_NODE_DATA_TYPE_FILE);
			}
		}
		close(fd);
		/* Keep newly installed standard descriptors open even when the
		 * original slave occupied one of them. Only its wrapper is consumed. */
		if (node->ctx.u.file.fd <= 2) node->ctx.u.file.fd = -1;
		rx = free_sys_node(rtx, list, node, 1);
		goto done;

close_spare:
		rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to establish controlling terminal"));
		close(fd);
		goto done;

os_error:
		rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to initialize login terminal"));
#else
		rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("controlling terminal setup is unavailable"));
#endif
	}

done:
	return return_sys_int(rtx, rx);
}

static int fnc_pipe (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	/* create low-level pipes */

	sys_list_t* sys_list;
	hawk_int_t rx;
	int fds[2];
	hawk_int_t flags = 0;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;

	if (hawk_rtx_getnargs(rtx) >= 3 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &flags) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}

#if defined(_WIN32)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_NULL);
#else
	if ((hawk_intmax_t)flags < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
	    (hawk_intmax_t)flags > (hawk_intmax_t)HAWK_TYPE_MAX(int))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("pipe flags out of range"));
		goto done;
	}
	if (flags < 0) flags = 0;

#if defined(HAVE_PIPE2)
	if (pipe2(fds, (int)flags) >= 0)
#else
	{
		int supported_flags = 0;

	#if defined(O_CLOEXEC) && defined(FD_CLOEXEC)
		supported_flags |= O_CLOEXEC;
	#endif
	#if defined(O_NONBLOCK)
		supported_flags |= O_NONBLOCK;
	#endif

		if ((int)flags & ~supported_flags)
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("unsupported pipe flags"));
			goto done;
		}
	}
	if (pipe(fds) >= 0)
#endif
	{
		sys_node_t* node1 = HAWK_NULL, * node2 = HAWK_NULL;

	#if defined(HAVE_PIPE2)
		/* do nothing extra */
	#else
		if (flags > 0)
		{
			int xflags;

		#if defined(O_CLOEXEC) && defined(FD_CLOEXEC)
			if (flags & O_CLOEXEC)
			{
				xflags = fcntl(fds[0], F_GETFD);
				if (xflags <= -1 || fcntl(fds[0], F_SETFD, xflags | FD_CLOEXEC) <= -1) goto fail_with_errno;
				xflags = fcntl(fds[1], F_GETFD);
				if (xflags <= -1 || fcntl(fds[1], F_SETFD, xflags | FD_CLOEXEC) <= -1) goto fail_with_errno;
			}
		#endif
		#if defined(O_NONBLOCK)
			if (flags & O_NONBLOCK)
			{
				xflags = fcntl(fds[0], F_GETFL);
				if (xflags <= -1 || fcntl(fds[0], F_SETFL, xflags | O_NONBLOCK) <= -1) goto fail_with_errno;
				xflags = fcntl(fds[1], F_GETFL);
				if (xflags <= -1 || fcntl(fds[1], F_SETFL, xflags | O_NONBLOCK) <= -1) goto fail_with_errno;
			}
		#endif
		}
	#endif
		node1 = new_sys_node_fd(rtx, sys_list, fds[0], 0);
		node2 = new_sys_node_fd(rtx, sys_list, fds[1], 0);
		if (node1 && node2)
		{
			int x;

			x = set_sys_output_pair(rtx,
				(hawk_val_ref_t*)hawk_rtx_getarg(rtx, 0), node1->id,
				(hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), node2->id);
			if (x <= -1) goto fail;

			/* successful so far */
			rx =  ERRNUM_TO_RC(HAWK_ENOERR);
		}
		else
		{
		fail:
			rx = copy_error_to_sys_list(rtx, sys_list);

		#if !defined(HAVE_PIPE2)
			goto close_pipe;

		fail_with_errno:
			rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);

		close_pipe:
		#endif
			if (node2) free_sys_node(rtx, sys_list, node2, 0);
			else close(fds[1]);
			if (node1) free_sys_node(rtx, sys_list, node1, 0);
			else close(fds[0]);
		}
	}
	else
	{
		rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
	}
#endif

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/* ------------------------------------------------------------------------ */

static int fnc_fchown (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (sys_node)
	{
		hawk_int_t uid, gid;

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &uid) <= -1 ||
		    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &gid) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
		}
		else
		{
		#if defined(_WIN32)
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_NULL);
		#else
			/* -1 leaves the corresponding owner unchanged, including for unsigned IDs. */
			if (uid != -1 && (uid < 0 || (hawk_uintmax_t)uid > (hawk_uintmax_t)HAWK_TYPE_MAX(uid_t)))
			{
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("user ID out of range"));
			}
			else if (gid != -1 && (gid < 0 || (hawk_uintmax_t)gid > (hawk_uintmax_t)HAWK_TYPE_MAX(gid_t)))
			{
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("group ID out of range"));
			}
			else
			{
				rx = fchown(sys_node->ctx.u.file.fd, (uid_t)uid, (gid_t)gid) <= -1?
					set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL):
					ERRNUM_TO_RC(HAWK_ENOERR);
			}
		#endif
		}
	}

	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_fchmod (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE, &rx);
	if (sys_node)
	{
		hawk_int_t mode;

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &mode) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
		}
		else if (!is_sys_mode_valid(mode))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("file mode out of range"));
		}
		else
		{
		#if defined(_WIN32)
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_NULL);
		#else
			rx = fchmod(sys_node->ctx.u.file.fd, (sys_mode_t)mode) <= -1?
				set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL):
				ERRNUM_TO_RC(HAWK_ENOERR);
		#endif
		}
	}

	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/* ------------------------------------------------------------------------ */

/*
	d = sys::opendir("/etc", sys::DIR_SORT);
	if (d >= 0)
	{
		while (sys::readdir(d,a) > 0) print a;
		sys::closedir(d);
	}

	#################################################

	d = sys::opendir("/tmp");
	if (d <= -1) print "opendir error", sys::errmsg();
	for (i = 0; i < 10; i++)
	{
		sys::readdir(d, a);
	       	print "[" a "]";
	}
	print "---";
	if (sys::resetdir(d, "/dev/mapper/fedora-root") <= -1)
	{
		print "reset failure:", sys::errmsg();
	}
	while (sys::readdir(d, a) > 0) print "[" a "]";
	sys::closedir(d);
*/

static int fnc_opendir (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node = HAWK_NULL;
	hawk_int_t flags = 0;
	hawk_ooch_t* pstr;
	hawk_oow_t plen;
	hawk_val_t* a0;
	hawk_dir_t* dir;
	hawk_int_t rx = ERRNUM_TO_RC(HAWK_EOTHER);

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;

	if (hawk_rtx_getnargs(rtx) >= 2 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &flags) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}

	if ((hawk_intmax_t)flags < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
	    (hawk_intmax_t)flags > (hawk_intmax_t)HAWK_TYPE_MAX(int))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("directory flags out of range"));
		goto done;
	}
	if (flags < 0) flags = 0;

	/* the path and returned entry names use hawk_ooch_t.
	 * script flags must not override their character encoding. */
	if (flags & (HAWK_DIR_BPATH | HAWK_DIR_UPATH))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("directory path encoding flags are not allowed"));
		goto done;
	}

	a0 = hawk_rtx_getarg(rtx, 0);
	pstr = hawk_rtx_getvaloocstr(rtx, a0, &plen);
	if (!pstr) goto fail;
	if (hawk_find_oochar_in_oochars(pstr, plen, '\0'))
	{
		hawk_rtx_freevaloocstr(rtx, a0, pstr);
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("path contains '\\0'"));
		goto done;
	}
	dir = hawk_dir_open(hawk_rtx_getgem(rtx), 0, pstr, (int)flags);
	hawk_rtx_freevaloocstr(rtx, a0, pstr);

	if (dir)
	{
		sys_node = new_sys_node_dir(rtx, sys_list, dir);
		if (sys_node)
		{
			rx = sys_node->id;
		}
		else
		{
			hawk_dir_close(dir);
			goto fail;
		}
	}
	else
	{
	fail:
		rx = copy_error_to_sys_list(rtx, sys_list);
	}

done:
	/*HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));*/
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_closedir (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx = ERRNUM_TO_RC(HAWK_ENOERR);

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_DIR, &rx);
	if (sys_node)
	{
		/* although free_sys_node() can handle other types, sys::closedir() is allowed to
		 * close nodes of the SYS_NODE_DATA_TYPE_DIR type only */
		rx = free_sys_node(rtx, sys_list, sys_node, 1);
	}

	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_readdir (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx = 0; /* no more entry */

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_DIR, &rx);
	if (sys_node)
	{
		hawk_dir_ent_t ent;

		rx = hawk_dir_read(sys_node->ctx.u.dir, &ent); /* assume -1 on error, 0 on no more entry, 1 when an entry is available */
		if (rx <= -1)
		{
		fail:
			rx = copy_error_to_sys_list(rtx, sys_list);
		}
		else if (rx > 0)
		{
			hawk_val_t* tmp;
			int x;

			tmp = hawk_rtx_makestrvalwithoocstr(rtx, ent.name);
			if (!tmp) goto fail;

			hawk_rtx_refupval_inline(rtx, tmp);
			x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), tmp);
			hawk_rtx_refdownval_inline(rtx, tmp);
			if (x <= -1) goto fail;
		}
	}

	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_resetdir (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx = ERRNUM_TO_RC(HAWK_ENOERR);

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_DIR, &rx);

	if (sys_node)
	{
		hawk_ooch_t* path;
		hawk_val_t* a1;
		hawk_oow_t len;

		a1 = hawk_rtx_getarg(rtx, 1);
		path = hawk_rtx_getvaloocstr(rtx, a1, &len);
		if (path)
		{
			int n;
			if (hawk_find_oochar_in_oochars(path, len, '\0'))
			{
				hawk_rtx_freevaloocstr(rtx, a1, path);
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("path contains '\\0'"));
				goto done;
			}
			n = hawk_dir_reset(sys_node->ctx.u.dir, path);
			hawk_rtx_freevaloocstr(rtx, a1, path);
			if (n <= -1) goto fail;
		}
		else
		{
		fail:
			rx = copy_error_to_sys_list(rtx, sys_list);
		}
	}

done:
	/* no error check for hawk_rtx_makeintval_inline() here since ret
	 * is 0 or -1. it will never fail for those numbers */
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/* ------------------------------------------------------------------------ */

static int fnc_fork (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
#if defined(_WIN32)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__OS2__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__DOS__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#else
	rx = fork();
	if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
#endif

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (retv == HAWK_NULL) return -1; /* hard failure. unable to create a return value */

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_wait (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t pid;
	hawk_val_t* retv;
	hawk_int_t rx;
	hawk_oow_t nargs;
	hawk_int_t opts = 0;
	int status;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	nargs = hawk_rtx_getnargs(rtx);
	if (nargs >= 3 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &opts) <= -1) goto oops;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &pid) <= -1) goto oops;

#if defined(_WIN32)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
	status = 0;
#elif defined(__OS2__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
	status = 0;
#elif defined(__DOS__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
	status = 0;
#else
	if ((hawk_intmax_t)pid < (hawk_intmax_t)HAWK_TYPE_MIN(pid_t) ||
	    (hawk_intmax_t)pid > (hawk_intmax_t)HAWK_TYPE_MAX(pid_t) ||
	    (hawk_intmax_t)opts < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
	    (hawk_intmax_t)opts > (hawk_intmax_t)HAWK_TYPE_MAX(int))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("wait process identifier or options out of range"));
		goto done;
	}
	rx = waitpid((pid_t)pid, &status, (int)opts);
	if (rx <= -1)
	{
		rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
	}
	else if (rx > 0)
	{
		if (nargs >= 2)
		{
			hawk_val_t* sv;
			int x;

			sv = hawk_rtx_makeintval_inline(rtx, status);
			if (!sv) goto oops;

			hawk_rtx_refupval_inline(rtx, sv);
			x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), sv);
			hawk_rtx_refdownval_inline(rtx, sv);
			if (x <= -1) goto oops;
		}
	}
#endif

#if !defined(_WIN32) && !defined(__OS2__) && !defined(__DOS__)
done:
#endif
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1; /* hard failure. unable to make a return value */

	hawk_rtx_setretval(rtx, retv);
	return 0;

oops:
	rx = copy_error_to_sys_list(rtx, sys_list);
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1;
	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_wifexited (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t wstatus, rv;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &wstatus) <= -1)
	{
		rv = copy_error_to_sys_list(rtx, sys_list);
	}
	else
	{
#if defined(WIFEXITED)
		/* Some BSD macros read an int through the argument's address. */
		int status = (int)wstatus;

		rv = !!WIFEXITED(status);
#else
		rv = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#endif
	}

	retv = hawk_rtx_makeintval_inline(rtx, rv);
	if (HAWK_UNLIKELY(!retv)) return -1;
	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_wexitstatus (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t wstatus, rv;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &wstatus) <= -1)
	{
		rv = copy_error_to_sys_list(rtx, sys_list);
	}
	else
	{
#if defined(WEXITSTATUS)
		int status = (int)wstatus;
		/* on some platforms(e.g. macosx 10.3 ppc), WEXITSTATUS((int)wstatus) wasn't
		 * working as expected. it needed an integer variable */
		rv = WEXITSTATUS(status);
#else
		rv = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#endif
	}

	retv = hawk_rtx_makeintval_inline(rtx, rv);
	if (HAWK_UNLIKELY(!retv)) return -1;
	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_wifsignaled (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t wstatus, rv;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &wstatus) <= -1)
	{
		rv = copy_error_to_sys_list(rtx, sys_list);
	}
	else
	{
#if defined(WIFSIGNALED)
		int status = (int)wstatus;

		rv = !!WIFSIGNALED(status);
#else
		rv = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#endif
	}

	retv = hawk_rtx_makeintval_inline(rtx, rv);
	if (HAWK_UNLIKELY(!retv)) return -1;
	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_wtermsig (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t wstatus, rv;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &wstatus) <= -1)
	{
		rv = copy_error_to_sys_list(rtx, sys_list);
	}
	else
	{
#if defined(WTERMSIG)
		int status = (int)wstatus;

		rv = WTERMSIG(status);
#else
		rv = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#endif
	}

	retv = hawk_rtx_makeintval_inline(rtx, rv);
	if (HAWK_UNLIKELY(!retv)) return -1;
	hawk_rtx_setretval(rtx, retv);
	return 0;
}

#if defined(WCOREDUMP)
static int fnc_wcoredump (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t wstatus, rv;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &wstatus) <= -1)
	{
		rv = copy_error_to_sys_list(rtx, sys_list);
	}
	else
	{
		int status = (int)wstatus;

		rv = !!WCOREDUMP(status);
	}

	retv = hawk_rtx_makeintval_inline(rtx, rv);
	if (HAWK_UNLIKELY(!retv)) return -1;
	hawk_rtx_setretval(rtx, retv);
	return 0;
}
#endif

static int fnc_kill (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	/* sys::kill() sends an OS-level signal. windows and os2 accept positive PIDs
	 * and SIGKILL only. windows also supports a signal-zero process check. */
	hawk_int_t pid, sig;
	hawk_val_t* retv;
	hawk_int_t rx;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &pid) <= -1 ||
	    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &sig) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
	}
	else
	{
#if defined(_WIN32)
		HANDLE proc;
		DWORD err, status;

		if (pid <= 0 || (hawk_uintmax_t)pid > (hawk_uintmax_t)HAWK_TYPE_MAX(DWORD))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL,
				HAWK_T("process identifier out of range - %jd"), (hawk_intmax_t)pid);
		}
		else if (sig < 0 || (hawk_intmax_t)sig > (hawk_intmax_t)HAWK_TYPE_MAX(int))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL,
				HAWK_T("signal number out of range - %jd"), (hawk_intmax_t)sig);
		}
		else if (sig != 0 && sig != SIGKILL)
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP,
				HAWK_T("unsupported signal number - %jd"), (hawk_intmax_t)sig);
		}
		else
		{
			proc = OpenProcess(sig == 0? SYNCHRONIZE: PROCESS_TERMINATE, FALSE, (DWORD)pid);
			if (!proc)
			{
				err = GetLastError();
				/* OpenProcess reports a nonexistent PID as ERROR_INVALID_PARAMETER. */
				rx = set_error_on_sys_list(rtx, sys_list,
					err == ERROR_INVALID_PARAMETER? HAWK_ENOENT: hawk_syserr_to_errnum(err),
					HAWK_T("unable to open process %jd - error %lu"), (hawk_intmax_t)pid, (unsigned long)err);
			}
			else
			{
				if (sig == 0)
				{
					/* a signaled process handle denotes a process that has exited. */
					status = WaitForSingleObject(proc, 0);
					if (status == WAIT_TIMEOUT) rx = 0;
					else if (status == WAIT_OBJECT_0)
					{
						rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOENT,
							HAWK_T("process %jd has exited"), (hawk_intmax_t)pid);
					}
					else
					{
						err = GetLastError();
						rx = set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(err),
							HAWK_T("unable to check process %jd - error %lu"), (hawk_intmax_t)pid, (unsigned long)err);
					}
				}
				else if (!TerminateProcess(proc, 255 + 1 + SIGKILL))
				{
					err = GetLastError();
					rx = set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(err),
						HAWK_T("unable to terminate process %jd - error %lu"), (hawk_intmax_t)pid, (unsigned long)err);
				}
				else rx = 0;
				CloseHandle(proc);
			}
		}
#elif defined(__OS2__)
		APIRET rc;

		if (pid <= 0 || (hawk_uintmax_t)pid > (hawk_uintmax_t)HAWK_TYPE_MAX(PID))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL,
				HAWK_T("process identifier out of range - %jd"), (hawk_intmax_t)pid);
		}
		else if (sig < 0 || (hawk_intmax_t)sig > (hawk_intmax_t)HAWK_TYPE_MAX(int))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL,
				HAWK_T("signal number out of range - %jd"), (hawk_intmax_t)sig);
		}
		else if (sig != SIGKILL)
		{
			/* DosKillProcess does not provide a signal-zero process check. */
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP,
				HAWK_T("unsupported signal number - %jd"), (hawk_intmax_t)sig);
		}
		else
		{
			/* kill only the specified process, not its descendants. */
			rc = DosKillProcess(DKP_PROCESS, (PID)pid);
			if (rc == NO_ERROR) rx = 0;
			else rx = set_error_on_sys_list(rtx, sys_list,
				rc == ERROR_INVALID_PROCID? HAWK_ENOENT: hawk_syserr_to_errnum(rc),
				HAWK_T("unable to terminate process %jd - error %lu"), (hawk_intmax_t)pid, (unsigned long)rc);
		}
#elif defined(__DOS__)
		/* TOOD: implement this*/
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#else
		if ((hawk_intmax_t)pid < (hawk_intmax_t)HAWK_TYPE_MIN(pid_t) || (hawk_intmax_t)pid > (hawk_intmax_t)HAWK_TYPE_MAX(pid_t))
		{
			rx = set_error_on_sys_list(
				rtx, sys_list, HAWK_EINVAL,
				HAWK_T("process identifier out of range - %jd"),
				(hawk_intmax_t)pid);
		}
		else if (sig < 0 || (hawk_intmax_t)sig > (hawk_intmax_t)HAWK_TYPE_MAX(int))
		{
			rx = set_error_on_sys_list(
				rtx, sys_list, HAWK_EINVAL,
				HAWK_T("signal number out of range - %jd"),
				(hawk_intmax_t)sig);
		}
		else
		{
			rx = kill(pid, sig);
			if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
		}
#endif
	}

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (HAWK_UNLIKELY(!retv)) return -1;
	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_raise (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	/* sys::raise() is to raise a virtual signal. if a signal handler is not set,
	 * you can't raise the signal. this behavior is different from sys::kill() which
	 * deals with OS-level signals */
	hawk_int_t sig;
	hawk_val_t* retv;
	hawk_int_t rx = -1;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &sig) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}

	if (sig < 0 || sig >= HAWK_COUNTOF(rtx->sig_handler))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("invalid signal number %jd"), (hawk_intmax_t)sig);
		goto done;
	}

	if (hawk_rtx_raisesig(rtx, (int)sig) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}
	rx = 0;

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (HAWK_UNLIKELY(!retv)) return -1;
	hawk_rtx_setretval(rtx, retv);
	return 0;
}


static int fnc_signal (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t sig;
	hawk_val_t* retv;
	hawk_val_t* a1;
	hawk_int_t rx = -1;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);
	hawk_fun_t* fun = HAWK_NULL;

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &sig) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}

	if (sig < 0 || sig >= HAWK_COUNTOF(rtx->sig_handler))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("invalid signal number %jd"), (hawk_intmax_t)sig);
		goto done;
	}

	a1 = hawk_rtx_getarg(rtx, 1);
	if (HAWK_RTX_GETVALTYPE(rtx, a1) == HAWK_VAL_NIL)
	{
		fun = HAWK_NULL;
	}
	else
	{
		fun = hawk_rtx_valtofun(rtx, a1);
		if (!fun)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
	}

	if (hawk_rtx_setsighandler(rtx, (int)sig, fun) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}

	rx = 0;

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (HAWK_UNLIKELY(!retv)) return -1;
	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_getpgid (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx, pid = 0;
	sys_list_t* list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!list)) return -1;
	if (hawk_rtx_getnargs(rtx) >= 1 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &pid) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, list);
		goto done;
	}
#if defined(ENABLE_TERMIOS) && (defined(HAVE_GETPGID) || defined(HAVE_GETPGRP))
	if (pid < 0 || (hawk_uintmax_t)pid > HAWK_TYPE_MAX(pid_t))
	{
		rx = set_error_on_sys_list(rtx, list, HAWK_EINVAL, HAWK_T("process identifier out of range"));
		goto done;
	}
#if defined(HAVE_GETPGID)
	rx = getpgid((pid_t)pid);
#else
	if (pid != 0 && pid != getpid())
	{
		rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("querying another process group is unavailable"));
		goto done;
	}
	rx = getpgrp();
#endif
	if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to get process group"));
#else
	rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("process groups are unavailable"));
#endif

done:
	return return_sys_int(rtx, rx);
}

static int fnc_setpgid (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx, pid, pgid;
	sys_list_t* list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!list)) return -1;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &pid) <= -1 ||
	    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &pgid) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, list);
		goto done;
	}
#if defined(ENABLE_TERMIOS) && defined(HAVE_SETPGID)
	if (pid < 0 || pgid < 0 || (hawk_uintmax_t)pid > HAWK_TYPE_MAX(pid_t) ||
	    (hawk_uintmax_t)pgid > HAWK_TYPE_MAX(pid_t))
		rx = set_error_on_sys_list(rtx, list, HAWK_EINVAL, HAWK_T("process or group identifier out of range"));
	else
	{
		rx = setpgid((pid_t)pid, (pid_t)pgid);
		if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to set process group"));
	}
#else
	rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("process groups are unavailable"));
#endif

done:
	return return_sys_int(rtx, rx);
}

static int fnc_setsid (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx;
	sys_list_t* list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!list)) return -1;
#if defined(ENABLE_TERMIOS) && defined(HAVE_SETSID)
	rx = setsid();
	if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, list, HAWK_T("unable to create session"));
#else
	rx = set_error_on_sys_list(rtx, list, HAWK_ENOIMPL, HAWK_T("sessions are unavailable"));
#endif
	return return_sys_int(rtx, rx);
}

static int fnc_getpid (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
#if defined(_WIN32)
	rx = GetCurrentProcessId();
	/* never fails */

#elif defined(__OS2__)
	PTIB tib;
	PPIB pib;
	APIRET rc;

	rc = DosGetInfoBlocks(&tib, &pib);
	if (rc == NO_ERROR)
	{
		rx = pib->pib_ulpid;
	}
	else
	{
		rx = set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(rc), HAWK_NULL);
	}

#elif defined(__DOS__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#else
	rx = getpid ();
	/* getpid() never fails */
#endif

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (retv == HAWK_NULL) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_gettid (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_intptr_t rx;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
#if defined(_WIN32)
	rx = GetCurrentThreadId();
	/* never fails */
#elif defined(__OS2__)
	PTIB tib;
	PPIB pib;
	APIRET rc;

	rc = DosGetInfoBlocks(&tib, &pib);
	if (rc == NO_ERROR)
	{
		if (tib->tib_ptib2) rx = tib->tib_ptib2->tib2_ultid;
		else rx = set_error_on_sys_list(rtx, sys_list, HAWK_ESYSERR, HAWK_NULL);
	}
	else
	{
		rx = set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(rc), HAWK_NULL);
	}

#elif defined(__DOS__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#else
	#if defined(SYS_gettid) && defined(HAWK_SYSCALL0)
	HAWK_SYSCALL0 (rx, SYS_gettid);
	#elif defined(SYS_gettid)
	rx = syscall(SYS_gettid);
	#else
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
	#endif
#endif

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (retv == HAWK_NULL) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_uname (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);
	hawk_val_t* retv;
	hawk_ooch_t sysname[64], nodename[256], release[64], version[128], machine[64];

	if (HAWK_UNLIKELY(!sys_list)) return -1;
#if defined(_WIN32)
	OSVERSIONINFOEXA vi;
	SYSTEM_INFO si;
	DWORD nsz;

	hawk_copy_oocstr(sysname, HAWK_COUNTOF(sysname), HAWK_T("Windows"));
	hawk_copy_oocstr(nodename, HAWK_COUNTOF(nodename), HAWK_T("unknown"));
	hawk_copy_oocstr(release, HAWK_COUNTOF(release), HAWK_T("unknown"));
	hawk_copy_oocstr(version, HAWK_COUNTOF(version), HAWK_T("unknown"));
	hawk_copy_oocstr(machine, HAWK_COUNTOF(machine), HAWK_T("unknown"));

	nsz = HAWK_COUNTOF(nodename);
#if defined(HAWK_OOCH_IS_UCH)
	GetComputerNameW((LPWSTR)nodename, &nsz);
#else
	GetComputerNameA((LPSTR)nodename, &nsz);
#endif

	HAWK_MEMSET(&vi, 0, HAWK_SIZEOF(vi));
	vi.dwOSVersionInfoSize = HAWK_SIZEOF(vi);
	if (GetVersionExA((OSVERSIONINFOA*)&vi))
	{
		hawk_rtx_fmttooocstr(rtx, release, HAWK_COUNTOF(release), HAWK_T("%u.%u.%u"),
			(unsigned)vi.dwMajorVersion, (unsigned)vi.dwMinorVersion, (unsigned)vi.dwBuildNumber);
		if (vi.szCSDVersion[0] != '\0')
		{
			hawk_rtx_fmttooocstr(rtx, version, HAWK_COUNTOF(version), HAWK_T("build %u %hs"),
				(unsigned)vi.dwBuildNumber, vi.szCSDVersion);
		}
		else
		{
			hawk_rtx_fmttooocstr(rtx, version, HAWK_COUNTOF(version), HAWK_T("build %u"),
				(unsigned)vi.dwBuildNumber);
		}
	}

	GetSystemInfo(&si);
	switch (si.wProcessorArchitecture)
	{
		case PROCESSOR_ARCHITECTURE_AMD64:
			hawk_copy_oocstr(machine, HAWK_COUNTOF(machine), HAWK_T("x86_64"));
			break;
		case PROCESSOR_ARCHITECTURE_INTEL:
			hawk_copy_oocstr(machine, HAWK_COUNTOF(machine), HAWK_T("x86"));
			break;
		case PROCESSOR_ARCHITECTURE_ARM:
			hawk_copy_oocstr(machine, HAWK_COUNTOF(machine), HAWK_T("arm"));
			break;
		case PROCESSOR_ARCHITECTURE_ARM64:
			hawk_copy_oocstr(machine, HAWK_COUNTOF(machine), HAWK_T("aarch64"));
			break;
		case PROCESSOR_ARCHITECTURE_IA64:
			hawk_copy_oocstr(machine, HAWK_COUNTOF(machine), HAWK_T("ia64"));
			break;
		default:
			copy_bcstr_to_oocstr(rtx, machine, HAWK_COUNTOF(machine), get_machine_name_for_build());
			break;
	}

#elif defined(__OS2__)
	hawk_copy_oocstr(sysname, HAWK_COUNTOF(sysname), HAWK_T("OS/2"));
	hawk_copy_oocstr(nodename, HAWK_COUNTOF(nodename), HAWK_T("unknown"));
	hawk_copy_oocstr(release, HAWK_COUNTOF(release), HAWK_T("unknown"));
	hawk_copy_oocstr(version, HAWK_COUNTOF(version), HAWK_T("unknown"));
	copy_bcstr_to_oocstr(rtx, machine, HAWK_COUNTOF(machine), get_machine_name_for_build());

#elif defined(__DOS__)
	hawk_copy_oocstr(sysname, HAWK_COUNTOF(sysname), HAWK_T("DOS"));
	hawk_copy_oocstr(nodename, HAWK_COUNTOF(nodename), HAWK_T("unknown"));
	hawk_copy_oocstr(release, HAWK_COUNTOF(release), HAWK_T("unknown"));
	hawk_copy_oocstr(version, HAWK_COUNTOF(version), HAWK_T("unknown"));
	copy_bcstr_to_oocstr(rtx, machine, HAWK_COUNTOF(machine), get_machine_name_for_build());

#else
	{
		struct utsname u;
	
		if (uname(&u) <= -1)
		{
			hawk_copy_oocstr(sysname, HAWK_COUNTOF(sysname), HAWK_T("Linux/Unix"));
			hawk_copy_oocstr(nodename, HAWK_COUNTOF(nodename), HAWK_T("unknown"));
			hawk_copy_oocstr(release, HAWK_COUNTOF(release), HAWK_T("unknown"));
			hawk_copy_oocstr(version, HAWK_COUNTOF(version), HAWK_T("unknown"));
			copy_bcstr_to_oocstr(rtx, machine, HAWK_COUNTOF(machine), get_machine_name_for_build());
		}
		else
		{
			copy_bcstr_to_oocstr(rtx, sysname, HAWK_COUNTOF(sysname), (const hawk_bch_t*)u.sysname);
			copy_bcstr_to_oocstr(rtx, nodename, HAWK_COUNTOF(nodename), (const hawk_bch_t*)u.nodename);
			copy_bcstr_to_oocstr(rtx, release, HAWK_COUNTOF(release), (const hawk_bch_t*)u.release);
			copy_bcstr_to_oocstr(rtx, version, HAWK_COUNTOF(version), (const hawk_bch_t*)u.version);
			copy_bcstr_to_oocstr(rtx, machine, HAWK_COUNTOF(machine), (const hawk_bch_t*)u.machine);
		}
	}
#endif

	{
		hawk_val_map_data_t md[5];
		HAWK_MEMSET(md, 0, HAWK_SIZEOF(md));

		md[0].key.ptr = HAWK_T("sysname");
		md[0].key.len = 7;
		md[0].type = HAWK_VAL_MAP_DATA_OOCSTR;
		md[0].vptr = sysname;

		md[1].key.ptr = HAWK_T("nodename");
		md[1].key.len = 8;
		md[1].type = HAWK_VAL_MAP_DATA_OOCSTR;
		md[1].vptr = nodename;

		md[2].key.ptr = HAWK_T("release");
		md[2].key.len = 7;
		md[2].type = HAWK_VAL_MAP_DATA_OOCSTR;
		md[2].vptr = release;

		md[3].key.ptr = HAWK_T("version");
		md[3].key.len = 7;
		md[3].type = HAWK_VAL_MAP_DATA_OOCSTR;
		md[3].vptr = version;

		md[4].key.ptr = HAWK_T("machine");
		md[4].key.len = 7;
		md[4].type = HAWK_VAL_MAP_DATA_OOCSTR;
		md[4].vptr = machine;

		retv = hawk_rtx_makemapvalwithdata(rtx, md, HAWK_COUNTOF(md));
		if (HAWK_UNLIKELY(!retv))
		{
			copy_error_to_sys_list(rtx, sys_list);
			return -1;
		}
	}

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_getppid (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
#if defined(_WIN32)
	DWORD pid;
	HANDLE ps;
	PROCESSENTRY32 p;

	pid = GetCurrentProcessId();
	ps = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (ps == INVALID_HANDLE_VALUE)
	{
		rx = set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(GetLastError()), HAWK_NULL);
	}
	else
	{
		rx = ERRNUM_TO_RC(HAWK_ENOENT);

		p.dwSize = HAWK_SIZEOF(p);
		if (Process32First(ps, &p))
		{
			do
			{
				if (p.th32ProcessID == pid)
				{
					rx = p.th32ParentProcessID; /* got it */
					break;
				}
			}
			while (Process32Next(ps, &p));
		}
		if (rx < 0)
		{
			DWORD err = GetLastError();
			rx = set_error_on_sys_list(rtx, sys_list,
				(err == ERROR_NO_MORE_FILES || err == ERROR_SUCCESS)? HAWK_ENOENT: hawk_syserr_to_errnum(err), HAWK_NULL);
		}

		CloseHandle (ps);
	}

#elif defined(__OS2__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#elif defined(__DOS__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#else
	rx = getppid();
#endif

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (retv == HAWK_NULL) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_getuid (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
#if defined(_WIN32)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#elif defined(__OS2__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#elif defined(__DOS__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#else
	rx = getuid();
#endif

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (retv == HAWK_NULL) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_getgid (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
#if defined(_WIN32)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#elif defined(__OS2__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#elif defined(__DOS__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#else
	rx = getgid();
#endif

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (retv == HAWK_NULL) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_geteuid (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
#if defined(_WIN32)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#elif defined(__OS2__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#elif defined(__DOS__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#else
	rx = geteuid();
#endif

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (retv == HAWK_NULL) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_getegid (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
#if defined(_WIN32)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#elif defined(__OS2__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#elif defined(__DOS__)
	/* TOOD: implement this*/
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);

#else
	rx = getegid();
#endif

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (retv == HAWK_NULL) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int val_to_ntime (hawk_rtx_t* rtx, hawk_val_t* val, hawk_ntime_t* nt)
{
	hawk_int_t lv;
	hawk_flt_t fv, limit, ns;
	hawk_ntime_sec_t maxsec;
	int x;

	maxsec = (hawk_ntime_sec_t)(((hawk_uintmax_t)1 << (HAWK_SIZEOF(hawk_ntime_sec_t) * 8 - 1)) - 1);
	x = hawk_rtx_valtonum(rtx, val, &lv, &fv);
	if (x == 0)
	{
		if (lv < -maxsec - 1 || lv > maxsec) goto invalid;
		nt->sec = lv;
		nt->nsec = 0;
	}
	else if (x >= 1)
	{
		/* the power-of-two upper bound is exact even with a narrow float type.
		 * ordered comparisons also reject NaN and infinities.
		 * [NOTE] fv is NaN, fv < limit is false, so !(fv < limit) is true. */
		limit = (hawk_flt_t)maxsec + 1.0;
		if (!(fv >= -limit && fv < limit)) goto invalid;
		nt->sec = (hawk_ntime_sec_t)fv;

		/* round the fraction to the nearest nanosecond rather than letting the
		 * conversion to an integer truncate it. a decimal fraction is rarely
		 * exact in binary, and which side of the intended value it lands on
		 * depends on the float type: 0.000001 times a billion comes out just
		 * above 1000 with an 80-bit long double and just below it with a
		 * 128-bit one, so truncation turns the same source text into 1000ns on
		 * one machine and 999ns - no microseconds at all, once a caller divides
		 * down - on another.
		 *
		 * the half is added away from zero because the cast truncates toward
		 * zero, not toward minus infinity: on the positive side truncation
		 * rounds down and wants +0.5, on the negative side it rounds up and
		 * wants -0.5. adding +0.5 to both would push a value like -999.2 to
		 * -998, further from the mark than plain truncation left it. */
		ns = HAWK_SEC_TO_NSEC(fv - nt->sec);
		nt->nsec = (hawk_ntime_nsec_t)(ns < 0? ns - 0.5: ns + 0.5);

		/* rounding can reach a whole second - 0.9999999999 does - which belongs
		 * in the seconds field. the range test above admits a value just short
		 * of maxsec + 1, so the carry can overflow and is rejected like any
		 * other out-of-range interval. */
		if (nt->nsec >= HAWK_NSECS_PER_SEC)
		{
			if (nt->sec >= maxsec) goto invalid;
			nt->sec++;
			nt->nsec -= HAWK_NSECS_PER_SEC;
		}
		else if (nt->nsec <= -HAWK_NSECS_PER_SEC)
		{
			if (nt->sec <= -maxsec - 1) goto invalid;
			nt->sec--;
			nt->nsec += HAWK_NSECS_PER_SEC;
		}

		if (nt->nsec < 0)
		{
			nt->sec--;
			nt->nsec += HAWK_NSECS_PER_SEC;
		}
		else if (fv < 0 && nt->sec == 0 && nt->nsec == 0)
		{
			/* Retain the sign when a negative fraction is smaller than one
			 * nanosecond, so interval validation cannot mistake it for zero. */
			nt->sec = -1;
			nt->nsec = HAWK_NSECS_PER_SEC - 1;
		}
	}

	return x;

invalid:
	hawk_rtx_seterrnum(rtx, HAWK_NULL, HAWK_EINVAL);
	return -1;
}

static int fnc_sleep (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_ntime_t nt;
	hawk_val_t* retv;
	hawk_int_t rx;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	rx = val_to_ntime(rtx, hawk_rtx_getarg(rtx, 0), &nt);
	if (rx <= -1)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}

	if (nt.sec < 0)
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("negative sleep interval"));
		goto done;
	}

#if defined(_WIN32) || defined(__OS2__)
	if (nt.sec > (HAWK_TYPE_MAX(hawk_uint32_t) / HAWK_MSECS_PER_SEC) ||
	    (nt.sec == (HAWK_TYPE_MAX(hawk_uint32_t) / HAWK_MSECS_PER_SEC) &&
	     HAWK_NSEC_TO_MSEC(nt.nsec) > (HAWK_TYPE_MAX(hawk_uint32_t) % HAWK_MSECS_PER_SEC)))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("sleep interval too large"));
		goto done;
	}
#endif

#if defined(_WIN32)
	if ((hawk_uint32_t)nt.sec * HAWK_MSECS_PER_SEC + HAWK_NSEC_TO_MSEC(nt.nsec) == INFINITE)
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("sleep interval denotes an infinite wait"));
		goto done;
	}
	Sleep((DWORD)((hawk_uint32_t)nt.sec * HAWK_MSECS_PER_SEC + HAWK_NSEC_TO_MSEC(nt.nsec)));
	rx = 0;
#elif defined(__OS2__)
	DosSleep((ULONG)((hawk_uint32_t)nt.sec * HAWK_MSECS_PER_SEC + HAWK_NSEC_TO_MSEC(nt.nsec)));
	rx = 0;
#elif defined(__DOS__)
	/* no high-resolution sleep() is available */
	#if (defined(__WATCOMC__) && (__WATCOMC__ < 1200))
	sleep(nt.sec);
	rx = 0;
	#else
	rx = sleep(nt.sec);
	#endif
#elif defined(HAVE_NANOSLEEP)
	{
		struct timespec req;
		req.tv_sec = nt.sec;
		req.tv_nsec = nt.nsec;
		rx = nanosleep(&req, HAWK_NULL);
	}
#elif defined(HAVE_SELECT)
	{
		struct timeval req;
		req.tv_sec = nt.sec;
		req.tv_usec = HAWK_NSEC_TO_USEC(nt.nsec);
		rx = select(0, HAWK_NULL, HAWK_NULL, HAWK_NULL, &req);
	}
#else
	/* no high-resolution sleep() is available */
	rx = sleep(nt.sec);
#endif
	if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_gettime (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);
	hawk_val_t* retv;
	hawk_ntime_t now;

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	/*
		sec = sys::gettime());
		sec = sys::gettime(&nanosec));
	*/

	if (hawk_get_ntime(&now) <= -1)
	{
		/* leave the output argument unchanged on clock failure. the time
		 * helper doesn't expose reliable native errors on every platform. */
		now.sec = set_error_on_sys_list(rtx, sys_list, HAWK_ESYSERR, HAWK_T("unable to get current time"));
	}
	else if (hawk_rtx_getnargs(rtx) >= 1)
	{
		hawk_val_t* tmp;
		int x;

		tmp = hawk_rtx_makeintval_inline(rtx, now.nsec);
		if (HAWK_UNLIKELY(!tmp)) goto fail;

		hawk_rtx_refupval_inline(rtx, tmp);
		x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 0), tmp);
		hawk_rtx_refdownval_inline(rtx, tmp);
		if (HAWK_UNLIKELY(x <= -1))
		{
		fail:
			/* Output failures are module errors; only failure to make the
			 * final return value should abort the runtime. */
			now.sec = copy_error_to_sys_list(rtx, sys_list);
		}
	}

	retv = hawk_rtx_makeintval_inline(rtx, now.sec);
	if (HAWK_UNLIKELY(!retv)) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int fnc_settime (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_val_t* retv;
	hawk_ntime_t now;
	hawk_int_t tmp;
	hawk_int_t rx;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	now.nsec = 0;

	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &tmp) <= -1) rx = copy_error_to_sys_list(rtx, sys_list);
	else
	{
		now.sec = tmp;
		if (hawk_set_ntime(&now) <= -1)
		{
		#if defined(_WIN32)
			DWORD err = GetLastError();
			rx = set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(err),
				HAWK_T("unable to set time - error %lu"), (unsigned long)err);
		#elif defined(__OS2__) || defined(__DOS__)
			/* hawk_set_ntime() does not expose the native error on these platforms. */
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_ESYSERR, HAWK_T("unable to set time"));
		#else
			rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_T("unable to set time"));
		#endif
		}
		else rx = 0;
	}

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}

static int parse_tm_field (const hawk_ooch_t** ptr, const hawk_ooch_t* end, int* value)
{
	const hawk_ooch_t* p = *ptr;
	unsigned int n = 0, limit;
	int negative = 0;

	while (p < end && hawk_is_ooch_space(*p)) p++;

	if (p < end && (*p == '-' || *p == '+')) negative = (*p++ == '-');
	if (p >= end || *p < '0' || *p > '9') return -1;

	limit = ((unsigned int)-1) >> 1;
	if (negative) limit++;
	while (p < end && *p >= '0' && *p <= '9')
	{
		if (n > (limit - (*p - '0')) / 10) return -1;
		n = n * 10 + (*p++ - '0');
	}
	if (p < end && !hawk_is_ooch_space(*p)) return -1;

	*value = negative? (n == limit? -((int)(limit - 1)) - 1: -(int)n): (int)n;
	*ptr = p;
	return 0;
}

#if defined(__HAIKU__)
static time_t native_mktime (struct tm* tm)
{
#if defined(HAVE_TIMELOCAL)
	return timelocal(tm);
#else
	return mktime(tm);
#endif
}

static int probe_mktime_before_epoch (void)
{
	static const time_t samples[] = { -946684800, -31536000, -86400, -2, -1, 0, 86400 };
	struct tm tm, * tmp;
	time_t t;
	hawk_oow_t i;
	int saved_errno = errno;
	int detected = 1;

	/* some Haiku libroot versions return t + 1 for pre-epoch times, with
	 * errno == 0 and a normalized calendar matching the incorrect result.
	 * probe local calendars, without changing TZ, and leave fixed versions
	 * alone. check older dates as well as both sides of the epoch. */
	for (i = 0; i < HAWK_COUNTOF(samples); i++)
	{
		t = samples[i];
	#if defined(HAVE_LOCALTIME_R)
		tmp = HAWK_LOCALTIME_R(&t, &tm);
	#else
		tmp = localtime(&t);
	#endif
		if (!tmp)
		{
			detected = 0;
			break;
		}
		tm = *tmp;
		tm.tm_wday = -1;
		errno = 0;
		t = native_mktime(&tm);
		if (tm.tm_wday == -1 || t != samples[i] + (samples[i] < 0? 1: 0))
		{
			detected = 0;
			break;
		}
	}

	errno = saved_errno;
	return detected;
}

static int is_mktime_before_epoch_zero (const struct tm* input)
{
	struct tm tm = *input;
	time_t t;
	int step;

	/* this function should be called only if the returned time is 0 because
	 * native zero is ambiguous: both -1(1 second beore epoch) and 0 become 0.
	 * convert a neighbor from the original fields, retaining libc's normalization
	 * of values such as second 60. at -1, advancing a second still produces zero;
	 * at the epoch, it produces one. avoid overflowing an INT_MAX second
	 * by looking backward instead. never treat a failed probe as success. */

	/* on buggy haiku,
	 *  Input                  Expected    Haiku result
	 *  1969-12-31 23:59:57          -3              -2
	 *  1969-12-31 23:59:58          -2              -1
	 *  1969-12-31 23:59:59          -1               0 <-- advance this
	 *  1970-01-01 00:00:00           0               0 <-- advance this
	 *  1970-01-01 00:00:01           1               1
	 *
	 * If someone calls sys::mktime like this, it's possible that tm.tm_sec
	 * can hit HAWK_TYPE_MAX(int):
	 *  BEGIN { print sys::mktime("1970 01 01 00 -35791394 2147483647") }
	 */
	step = (tm.tm_sec < HAWK_TYPE_MAX(int))? 1: -1;
	tm.tm_sec += step;
	tm.tm_wday = -1;
	errno = 0;
	t = native_mktime(&tm);
	return tm.tm_wday != -1 && t == (time_t)(step > 0? 0: -1);
}
#endif

#if !defined(_WIN32) || defined(HAVE_TIMELOCAL)
/* tell if a calendar normalized by mktime() is that of the timestamp -1.
 * some old implementations (e.g. sco openserver 5) return -1 on overflow
 * without preserving tm_wday or setting errno, leaving a meaningless calendar
 * in tm. a successful conversion to -1 leaves the calendar of localtime(-1). */
static int is_mktime_minus_one (const struct tm* tm)
{
	time_t t = (time_t)-1;
	struct tm* lt;
#if defined(HAVE_LOCALTIME_R)
	struct tm ltm;
	lt = HAWK_LOCALTIME_R(&t, &ltm);
#else
	lt = localtime(&t);
#endif
	return lt && lt->tm_year == tm->tm_year && lt->tm_mon == tm->tm_mon &&
	       lt->tm_mday == tm->tm_mday && lt->tm_hour == tm->tm_hour &&
	       lt->tm_min == tm->tm_min && lt->tm_sec == tm->tm_sec;
}
#endif

static int fnc_mktime (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_ntime_t nt;
	hawk_val_t* retv;
	sys_list_t* sys_list = rtx_to_sys_list(rtx, fi);

	if (HAWK_UNLIKELY(!sys_list)) return -1;
	if (hawk_rtx_getnargs(rtx) >= 1)
	{
		hawk_ooch_t* str;
		const hawk_ooch_t* p, * end;
		hawk_oow_t len;
		hawk_val_t* a0;
		struct tm tm;
	#if defined(__HAIKU__)
		struct tm input_tm;
	#endif
		time_t t;
		int failed;
		int minint = -((int)(((unsigned int)-1) >> 1)) - 1;

		a0 = hawk_rtx_getarg(rtx, 0);
		str = hawk_rtx_getvaloocstr(rtx, a0, &len);
		if (HAWK_UNLIKELY(!str))
		{
			/* input conversion errors are module errors, just like malformed time
			 * fields. keep the script running so it can inspect errmsg(). */
			nt.sec = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		p = str;
		end = str + len;

		HAWK_MEMSET(&tm, 0, HAWK_SIZEOF(tm));
		/* YYYY MM DD HH MM SS[ DST]; reject overflow before arithmetic. */
		if (parse_tm_field(&p, end, &tm.tm_year) <= -1 || tm.tm_year < minint + 1900 ||
		    parse_tm_field(&p, end, &tm.tm_mon) <= -1 || tm.tm_mon == minint ||
		    parse_tm_field(&p, end, &tm.tm_mday) <= -1 ||
		    parse_tm_field(&p, end, &tm.tm_hour) <= -1 ||
		    parse_tm_field(&p, end, &tm.tm_min) <= -1 ||
		    parse_tm_field(&p, end, &tm.tm_sec) <= -1) goto invalid;
		tm.tm_year -= 1900;
		tm.tm_mon--;

		while (p < end && hawk_is_ooch_space(*p)) p++;
		if (p < end)
		{
			if (parse_tm_field(&p, end, &tm.tm_isdst) <= -1) goto invalid;
			while (p < end && hawk_is_ooch_space(*p)) p++;
			if (p < end) goto invalid;
		}
		hawk_rtx_freevaloocstr(rtx, a0, str);
		/* checking for -1 alone would reject the valid second before the epoch.
		 * clearing errno before conversion was an earlier attempt to distinguish
		 * that timestamp from failure, but successful timezone initialization can
		 * leave errno set (e.g. ENOENT while looking up TZ=utc, where there is no file name utc in tzdata).
		 * conversely, some CRTs return -1 on failure without setting errno.
		 * use an invalid weekday as a sentinel: success replaces it with 0..6;
		 * failure leaves it unchanged as specified by C23/POSIX.1-2024 and implemented by glibc.
		 * older non-Windows implementations must preserve this sentinel on failure as well.
		 * windows CRT excludes negative timestamps, so -1 always indicates failure.
		 * keep clearing errno to obtain a fresh diagnostic after detecting failure. */
		tm.tm_wday = -1;
	#if defined(__HAIKU__)
		input_tm = tm;
	#endif
		errno = 0;
	#if defined(HAVE_TIMELOCAL)
		t = timelocal(&tm);
	#else
		t = mktime(&tm);
	#endif
	#if defined(_WIN32) && !defined(HAVE_TIMELOCAL)
		failed = (t == (time_t)-1);
	#else
		failed = (t == (time_t)-1 && (tm.tm_wday == -1 || !is_mktime_minus_one(&tm)));
	#endif
		if (failed)
		{
			if (errno != 0)
			{
				nt.sec = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_T("unable to convert local time"));
			}
			else
			{
				nt.sec = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("local time is outside the supported range"));
			}
		}
		else
		{
			nt.sec = t;
		#if defined(__HAIKU__)
			if (sys_list->ctx.mktime_before_epoch &&
			    (t < 0 || (t == 0 && is_mktime_before_epoch_zero(&input_tm)))) nt.sec--;
		#endif
			/* a valid negative timestamp can overlap a module error code.
			 * clear stale diagnostics so errmsg() distinguishes success. */
			clear_error_on_sys_list(rtx, sys_list);
		}
		goto done;

	invalid:
		hawk_rtx_freevaloocstr(rtx, a0, str);
		nt.sec = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL,
			HAWK_T("invalid time specification - expected YYYY MM DD HH MM SS [DST] with integer fields in range"));
	}
	else
	{
		if (hawk_get_ntime(&nt) <= -1)
			nt.sec = set_error_on_sys_list(rtx, sys_list, HAWK_ESYSERR, HAWK_T("unable to get current time"));
		else
			sys_list->ctx.errmsg[0] = '\0';
	}

done:
	retv = hawk_rtx_makeintval_inline(rtx, nt.sec);
	if (HAWK_UNLIKELY(!retv)) return -1;

	hawk_rtx_setretval(rtx, retv);
	return 0;
}


#define STRFTIME_UTC (1 << 0)

/*
 * sys::strftime("%Y-%m-%d %H:%M:%S %z", sys::gettime());
 * sys::strftime("%Y-%m-%d %H:%M:%S %z", sys::gettime(), sys::STRFTIME_UTC);
 */
static int fnc_strftime (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_bch_t* fmt, * tmpfmt, * buf, * tmp;
	hawk_bch_t staticbuf[64];
	hawk_oow_t len, capa, sl;
	hawk_val_t* retv;
	hawk_int_t seconds, flags = 0;
	struct tm tm, * tmx;
#if defined(_WIN32)
	__time64_t t;
#else
	time_t t;
#endif

	fmt = hawk_rtx_valtobcstrdup(rtx, hawk_rtx_getarg(rtx, 0), &len);
	if (HAWK_UNLIKELY(!fmt)) return -1;

	buf = staticbuf;
	capa = HAWK_COUNTOF(staticbuf);

	/* hawk strings have an explicit length; libc would silently discard the
	 * format suffix after an embedded NUL. Report this as a module error so
	 * the script can inspect the result and continue. */
	if (hawk_find_bchar_in_bchars(fmt, len, '\0'))
	{
		hawk_int_t rx;
		sys_list_t* sys_list;

		sys_list = rtx_to_sys_list(rtx, fi);
		if (HAWK_UNLIKELY(!sys_list)) goto oops;
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("time format contains an embedded NUL character"));
		retv = hawk_rtx_makeintval_inline(rtx, rx);
		if (HAWK_UNLIKELY(!retv)) goto oops;
		goto done;
	}

	/* a literal prefix makes a successful empty expansion distinguishable
	 * from strftime's zero return for an insufficient buffer. */
	if (len > HAWK_TYPE_MAX(hawk_oow_t) - 2)
	{
		hawk_rtx_seterrnum(rtx, HAWK_NULL, HAWK_ENOMEM);
		goto oops;
	}
	tmpfmt = hawk_rtx_reallocmem(rtx, fmt, len + 2);
	if (HAWK_UNLIKELY(!tmpfmt)) goto oops;

	fmt = tmpfmt;
	HAWK_MEMMOVE(fmt + 1, fmt, len + 1);
	fmt[0] = ' '; /* distinguish successful empty expansion from insufficient buffer */

	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &seconds) <= -1) goto oops;
	t = seconds;

	if (hawk_rtx_getnargs(rtx) >= 3 &&
	    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &flags) <= -1) goto oops;
	if (flags < 0) flags = 0;
	errno = 0;
	if (flags & STRFTIME_UTC)
	{
	#if defined(_WIN32)
		tmx = (_gmtime64_s(&tm, &t) != 0? HAWK_NULL: &tm);
	#elif defined(HAVE_GMTIME_R)
		tmx = HAWK_GMTIME_R(&t, &tm);
	#else
		tmx = gmtime(&t);
	#endif
	}
	else
	{
	#if defined(_WIN32)
		tmx = (_localtime64_s(&tm, &t) != 0? HAWK_NULL: &tm);
	#elif defined(HAVE_LOCALTIME_R)
		tmx = HAWK_LOCALTIME_R(&t, &tm);
	#else
		tmx = localtime(&t);
	#endif
	}
	if (!tmx)
	{
		int err = errno;
		if (err != 0)
			hawk_rtx_seterrbfmt(rtx, HAWK_NULL, hawk_errno_to_errnum(err), "unable to convert time - %hs", strerror(err));
		else
			hawk_rtx_seterrbfmt(rtx, HAWK_NULL, HAWK_EINVAL, "unable to convert time");
		goto oops;
	}
	/* gmtime/localtime can return static storage; retain one stable copy. */
	if (tmx != &tm) tm = *tmx;

/*
man strftime >>>

RETURN VALUE
       The strftime() function returns the number of bytes placed in the array s, not including the  terminating  null  byte,  provided  the
       string,  including  the  terminating  null  byte,  fits.  Otherwise, it returns 0, and the contents of the array is undefined.  (This
       behavior applies since at least libc 4.4.4; very old versions of libc, such as libc 4.4.1, would return max  if  the  array  was  too
       small.)

       Note that the return value 0 does not necessarily indicate an error; for example, in many locales %p yields an empty string.
*/

	while (1)
	{
		/* some implementations report invalid formats through errno. clear
		 * stale errors before distinguishing these from a short buffer.
		 *
		 * "%Q" produced the returned value of zero with errno=EINVAL on win32 under wine.
		 * despite the leading space injected, it has this behavior when the format string
		 * itself is determined to be invalid. the code here resets errno to 0 before
		 * calling strftime() and check it after the call.
		 */

		errno = 0;
		sl = strftime(buf, capa, fmt, &tm);
		/* the leading space guarantees at least one output byte on success.
		 * sl == 0 therefore cannot indicate a successful empty expansion. */
		if (sl > 0 && sl < capa) break;
		if (sl == 0 && errno != 0 && errno != ERANGE)
		{
			int err = errno;
			hawk_rtx_seterrbfmt(rtx, HAWK_NULL, hawk_errno_to_errnum(err), "unable to format time - %hs", strerror(err));
			goto oops;
		}
		if (capa > HAWK_TYPE_MAX(hawk_oow_t) / 2)
		{
			hawk_rtx_seterrnum(rtx, HAWK_NULL, HAWK_ENOMEM);
			goto oops;
		}
		capa *= 2;

		tmp = hawk_rtx_reallocmem(rtx, buf == staticbuf? HAWK_NULL: buf, capa);
		if (HAWK_UNLIKELY(!tmp)) goto oops;

		buf = tmp;
	}

	/* buf + 1, sl - 1 to skip the leading space and exclude it from the output length */
	retv = hawk_rtx_makestrvalwithbchars(rtx, buf + 1, sl - 1);
	if (HAWK_UNLIKELY(!retv)) goto oops;

done:
	if (buf != staticbuf) hawk_rtx_freemem(rtx, buf);
	hawk_rtx_freemem(rtx, fmt);
	hawk_rtx_setretval(rtx, retv);
	return 0;

oops:
	if (buf != staticbuf) hawk_rtx_freemem(rtx, buf);
	hawk_rtx_freemem(rtx, fmt);
	return -1;
}

/*
if (sys::getenv("PATH", v) <= -1) print "error -", sys::errmsg();
else print v;

for normal operations related to environment variables,
the script must use the global variable ENVIRON. internally,
libc's getenv/setenv/unsetenv/clearenv are not thread-safe.

however, this function is provided for convenience and doesn't
reflect the changes in ENVIRON.
*/
static int fnc_getenv (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* a0;
	hawk_bch_t* var;
	hawk_oow_t len;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;

	a0 = hawk_rtx_getarg(rtx, 0);
	var = hawk_rtx_getvalbcstr(rtx, a0, &len);
	if (var)
	{
		hawk_bch_t* val;

		if (hawk_find_bchar_in_bchars(var, len, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			hawk_rtx_freevalbcstr(rtx, a0, var);
		}
		else
		{
			val = getenv(var);
			hawk_rtx_freevalbcstr(rtx, a0, var);

			if (val)
			{
				hawk_val_t* tmp;
				int x;

				tmp = hawk_rtx_makestrvalwithbcstr(rtx, val);
				if (!tmp) goto fail;

				hawk_rtx_refupval_inline(rtx, tmp);
				x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), tmp);
				hawk_rtx_refdownval_inline(rtx, tmp);
				if (x <= -1) goto fail;

				rx = ERRNUM_TO_RC(HAWK_ENOERR);
			}
			else
			{
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOENT, HAWK_NULL);
			}
		}
	}
	else
	{
	fail:
		rx = copy_error_to_sys_list(rtx, sys_list);
	}

	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/* ------------------------------------------------------------ */

#if !defined(_WIN32)
static const hawk_bch_t* temp_dir_getenv (const hawk_bch_t* name, void* ctx)
{
	return getenv(name);
}
#endif

static int fnc_tempname (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
#if defined(_WIN32)
	static const hawk_ooch_t default_prefix[] = HAWK_T("hawk-");
	hawk_ooch_t* prefix_buf = HAWK_NULL;
	const hawk_ooch_t* prefix = default_prefix;
	hawk_ooch_t* tmpdir = HAWK_NULL;
	hawk_ooch_t* path = HAWK_NULL;
#else
	static const hawk_bch_t default_prefix[] = HAWK_BT("hawk-");
	hawk_bch_t* prefix_buf = HAWK_NULL;
	const hawk_bch_t* prefix = default_prefix;
	hawk_bch_t* tmpdir = HAWK_NULL;
	hawk_bch_t* path = HAWK_NULL;
#endif
	sys_list_t* sys_list;
	hawk_val_t* prefix_arg = HAWK_NULL;
	hawk_val_t* retv = HAWK_NULL;
	hawk_oow_t prefix_len = HAWK_COUNTOF(default_prefix) - 1;
	hawk_oow_t tmpdir_len, path_len, extra, i;
	hawk_fio_t* fio;
	int need_sep;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;

	if (hawk_rtx_getnargs(rtx) >= 1)
	{
		prefix_arg = hawk_rtx_getarg(rtx, 0);
#if defined(_WIN32)
		prefix_buf = hawk_rtx_getvaloocstr(rtx, prefix_arg, &prefix_len);
#else
		prefix_buf = hawk_rtx_getvalbcstr(rtx, prefix_arg, &prefix_len);
#endif
		if (!prefix_buf)
		{
			copy_error_to_sys_list(rtx, sys_list);
			goto soft_fail;
		}
		prefix = prefix_buf;

#if defined(_WIN32)
		if (hawk_find_oochar_in_oochars(prefix, prefix_len, '\0'))
#else
		if (hawk_find_bchar_in_bchars(prefix, prefix_len, '\0'))
#endif
		{
			set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("invalid temporary file prefix"));
			goto soft_fail;
		}
		for (i = 0; i < prefix_len; i++)
		{
			if (HAWK_IS_PATH_SEP(prefix[i]))
			{
				set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("temporary file prefix contains a path separator"));
				goto soft_fail;
			}
		}
	}

#if defined(_WIN32)
	tmpdir = hawk_get_temp_dir(hawk_rtx_getgem(rtx), HAWK_NULL, HAWK_NULL);
#else
	tmpdir = hawk_get_temp_dir_bcstr(hawk_rtx_getgem(rtx), temp_dir_getenv, HAWK_NULL);
#endif
	if (!tmpdir)
	{
		copy_error_to_sys_list(rtx, sys_list);
		goto soft_fail;
	}

#if defined(_WIN32)
	tmpdir_len = hawk_count_oocstr(tmpdir);
#else
	tmpdir_len = hawk_count_bcstr(tmpdir);
#endif
	need_sep = tmpdir_len > 0 && !HAWK_IS_PATH_SEP(tmpdir[tmpdir_len - 1]);
#if defined(vms) || defined(__vms)
	if (tmpdir_len > 0 && tmpdir[tmpdir_len - 1] == ':') need_sep = 0;
#endif

	/* Four trailing characters are replaced by HAWK_FIO_TEMPORARY. */
	extra = 5 + need_sep; /* random suffix plus terminating null */
	if (prefix_len > HAWK_TYPE_MAX(hawk_oow_t) - extra ||
	    tmpdir_len > HAWK_TYPE_MAX(hawk_oow_t) - prefix_len - extra)
	{
		set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("temporary file path too long"));
		goto soft_fail;
	}
	path_len = tmpdir_len + need_sep + prefix_len + 4;
	if (path_len >= HAWK_TYPE_MAX(hawk_oow_t) / HAWK_SIZEOF(*path))
	{
		set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("temporary file path too long"));
		goto soft_fail;
	}
	path = hawk_rtx_allocmem(rtx, (path_len + 1) * HAWK_SIZEOF(*path));
	if (HAWK_UNLIKELY(!path))
	{
		copy_error_to_sys_list(rtx, sys_list);
		goto soft_fail;
	}

	HAWK_MEMCPY(path, tmpdir, tmpdir_len * HAWK_SIZEOF(*path));
	i = tmpdir_len;
	if (need_sep)
	{
		/* TODO: no hardcoding? */
#if defined(_WIN32) || defined(__OS2__) || defined(__DOS__)
		path[i++] = '\\';
#else
		path[i++] = '/';
#endif
	}
	HAWK_MEMCPY(&path[i], prefix, prefix_len * HAWK_SIZEOF(*path));
	i += prefix_len;
	for (; i < path_len; i++) path[i] = '0';
	path[path_len] = '\0';

	fio = hawk_fio_open(
		hawk_rtx_getgem(rtx), 0, (const hawk_ooch_t*)path,
	#if !defined(_WIN32)
		HAWK_FIO_BCSTRPATH |
	#endif
		HAWK_FIO_TEMPORARY | HAWK_FIO_WRITE |
		HAWK_FIO_CREATE | HAWK_FIO_EXCLUSIVE,
		HAWK_FIO_RUSR | HAWK_FIO_WUSR
	);
	if (!fio)
	{
		copy_error_to_sys_list(rtx, sys_list);
		goto soft_fail;
	}
	hawk_fio_close(fio);

#if defined(_WIN32)
	retv = hawk_rtx_makestrvalwithoocstr(rtx, path);
#else
	retv = hawk_rtx_makestrvalwithbcstr(rtx, path);
#endif
	if (!retv)
	{
#if defined(_WIN32)
		DeleteFile(path);
#else
		remove(path);
#endif
		goto hard_fail;
	}
	hawk_rtx_setretval(rtx, retv);

	if (path) hawk_rtx_freemem(rtx, path);
	if (tmpdir) hawk_rtx_freemem(rtx, tmpdir);
#if defined(_WIN32)
	if (prefix_buf) hawk_rtx_freevaloocstr(rtx, prefix_arg, prefix_buf);
#else
	if (prefix_buf) hawk_rtx_freevalbcstr(rtx, prefix_arg, prefix_buf);
#endif
	return 0;

soft_fail:
	retv = hawk_rtx_makestrvalwithoocstr(rtx, HAWK_T(""));
	if (!retv) goto hard_fail;
	hawk_rtx_setretval(rtx, retv);

hard_fail:
	if (path) hawk_rtx_freemem(rtx, path);
	if (tmpdir) hawk_rtx_freemem(rtx, tmpdir);
#if defined(_WIN32)
	if (prefix_buf) hawk_rtx_freevaloocstr(rtx, prefix_arg, prefix_buf);
#else
	if (prefix_buf) hawk_rtx_freevalbcstr(rtx, prefix_arg, prefix_buf);
#endif
	return retv? 0: -1;
}

/* ------------------------------------------------------------ */

/*
BEGIN {
	if (sys::getnwifcfg("eth0", sys::NWIFCFG_IN6, x) >= 0)
	{
	    for (i in x) print i, x[i];
	}
	else
	{
	    print "Error:", sys::errmsg();
	}
}
*/
static int fnc_getifcfg (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_ifcfg_t cfg;
	hawk_rtx_valtostr_out_t out;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;

	HAWK_MEMSET(&cfg, 0, HAWK_SIZEOF(cfg));

	out.type = HAWK_RTX_VALTOSTR_CPLCPY;
	out.u.cplcpy.ptr = cfg.name;
	out.u.cplcpy.len = HAWK_COUNTOF(cfg.name);
	if (hawk_rtx_valtostr(rtx, hawk_rtx_getarg(rtx, 0), &out) >= 0)
	{
		hawk_int_t type;
		hawk_ooch_t ethw[32];
		hawk_val_map_data_t md[6];
		hawk_oow_t md_count;
		hawk_val_t* tmp;
		int x;

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &type) <= -1) goto fail;

		if (hawk_find_oochar_in_oochars(cfg.name, out.u.cplcpy.len, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("interface name contains '\\0'"));
			goto done;
		}
		if (type != HAWK_IFCFG_IN4 && type != HAWK_IFCFG_IN6)
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("invalid interface address family"));
			goto done;
		}

		cfg.type = (hawk_ifcfg_type_t)type;
		if (hawk_gem_getifcfg(hawk_rtx_getgem(rtx), &cfg) <= -1) goto fail;

		/* make a map value containg configuration */
		HAWK_MEMSET(md, 0, HAWK_SIZEOF(md));

		md[0].key.ptr = HAWK_T("index");
		md[0].key.len = 5;
		md[0].type = HAWK_VAL_MAP_DATA_INT;
		md[0].type_size = HAWK_SIZEOF(cfg.index);
		md[0].vptr = &cfg.index;

		md[1].key.ptr = HAWK_T("mtu");
		md[1].key.len = 3;
		md[1].type = HAWK_VAL_MAP_DATA_INT;
		md[1].type_size = HAWK_SIZEOF(cfg.mtu);
		md[1].vptr = &cfg.mtu;

		md[2].key.ptr = HAWK_T("addr");
		md[2].key.len = 4;
		md[2].type = HAWK_VAL_MAP_DATA_OOCSTR;
		hawk_gem_skadtooocstr (hawk_rtx_getgem(rtx), &cfg.addr, sys_list->ctx.skadbuf[0], HAWK_COUNTOF(sys_list->ctx.skadbuf[0]), HAWK_SKAD_TO_OOCSTR_ADDR);
		md[2].vptr = sys_list->ctx.skadbuf[0];

		md[3].key.ptr = HAWK_T("mask");
		md[3].key.len = 4;
		md[3].type = HAWK_VAL_MAP_DATA_OOCSTR;
		hawk_gem_skadtooocstr (hawk_rtx_getgem(rtx), &cfg.mask, sys_list->ctx.skadbuf[1], HAWK_COUNTOF(sys_list->ctx.skadbuf[1]), HAWK_SKAD_TO_OOCSTR_ADDR);
		md[3].vptr = sys_list->ctx.skadbuf[1];

		md[4].key.ptr = HAWK_T("ethw");
		md[4].key.len = 4;
		md[4].type = HAWK_VAL_MAP_DATA_OOCSTR;
		hawk_rtx_fmttooocstr(rtx, ethw, HAWK_COUNTOF(ethw), HAWK_T("%02X:%02X:%02X:%02X:%02X:%02X"),
			cfg.ethw[0], cfg.ethw[1], cfg.ethw[2], cfg.ethw[3], cfg.ethw[4], cfg.ethw[5]);
		md[4].vptr = ethw;
		md_count = 5;

		if (cfg.flags & (HAWK_IFCFG_LINKUP | HAWK_IFCFG_LINKDOWN))
		{
			md[5].key.ptr = HAWK_T("link");
			md[5].key.len = 4;
			md[5].type = HAWK_VAL_MAP_DATA_OOCSTR;
			md[5].vptr = (cfg.flags & HAWK_IFCFG_LINKUP)? HAWK_T("up"): HAWK_T("down");
			md_count++;
		}

		tmp = hawk_rtx_makemapvalwithdata(rtx, md, md_count);
		if (!tmp) goto fail;

		hawk_rtx_refupval_inline(rtx, tmp);
		x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 2), tmp);
		hawk_rtx_refdownval_inline(rtx, tmp);
		if (x <= -1) goto fail;

		rx = ERRNUM_TO_RC(HAWK_ENOERR);
	}
	else
	{
	fail:
		rx = copy_error_to_sys_list(rtx, sys_list);
	}

done:
	/* no error check for hawk_rtx_makeintval_inline() since ret is 0 or -1 */
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}
/* ------------------------------------------------------------ */

static void* pio_env_maker (hawk_pio_env_mk_type_t env_mk_type, void* ctx)
{
	hawk_rtx_t* rtx = (hawk_rtx_t*)ctx;
	/* fnc_system() passes this function to hawk_pio_open only if
	 * rtx->rio.env_mk is not HAWK_NULL */
	HAWK_ASSERT(rtx->rio.env_mk != HAWK_NULL);
	return rtx->rio.env_mk(rtx, env_mk_type);
}

static int fnc_system (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* a0;
	hawk_val_t* retv;
	hawk_ooch_t* str;
	hawk_pio_t* pio = HAWK_NULL;
	hawk_oow_t len;
	hawk_int_t rx;
	hawk_uintmax_t status;
	int n;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;

	a0 = hawk_rtx_getarg(rtx, 0);
	str = hawk_rtx_getvaloocstr(rtx, a0, &len);
	if (!str)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}

	/* the target name contains a null character. make system return -1 */
	if (hawk_find_oochar_in_oochars(str, len, '\0'))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
		goto done;
	}

	pio = hawk_pio_open(
		hawk_rtx_getgem(rtx),
		0,
		str,
		HAWK_PIO_SHELL | HAWK_PIO_NOCLOEXEC,
		(rtx->rio.env_mk? pio_env_maker: (hawk_pio_env_mk_t)HAWK_NULL),
		rtx
	);

	if (!pio)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}

	n = hawk_pio_waitex(pio, &status);
	if (n <= -1) rx = copy_error_to_sys_list(rtx, sys_list);
	else if (n == 0) rx = 256;
	else if (status > (hawk_uintmax_t)(HAWK_TYPE_MAX(hawk_uint_t) >> 1))
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("process exit status out of range"));
	else rx = (hawk_int_t)status;

done:
	if (pio) hawk_pio_close(pio);
	if (str) hawk_rtx_freevaloocstr(rtx, a0, str);

	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1;
	hawk_rtx_setretval(rtx, retv);
	return 0;
}

/* ------------------------------------------------------------ */

static int fnc_chroot (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* a0;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	a0 = hawk_rtx_getarg(rtx, 0);

#if defined(_WIN32)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__OS2__)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__DOS__)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#else
	{
		hawk_bch_t* str;
		hawk_oow_t len;

		str = hawk_rtx_getvalbcstr(rtx, a0, &len);
		if (!str)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		/* the target name contains a null character. */
		if (hawk_find_bchar_in_bchars(str, len, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

		rx = HAWK_CHROOT(str);
		if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);

	done:
		if (str) hawk_rtx_freevalbcstr(rtx, a0, str);
	}
#endif

	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/* ------------------------------------------------------------ */

static int fnc_chmod (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* a0;
	hawk_int_t rx;
	hawk_int_t mode = DEFAULT_MODE;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	a0 = hawk_rtx_getarg(rtx, 0);

	if (hawk_rtx_getnargs(rtx) >= 2)
	{
		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &mode) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
			return 0;
		}

		if (mode < 0) mode = DEFAULT_MODE;
	}

	if (!is_sys_mode_valid(mode))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("file mode out of range"));
		hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
		return 0;
	}

#if defined(_WIN32)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__OS2__)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__DOS__)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#else
	{
		hawk_bch_t* str;
		hawk_oow_t len;

		str = hawk_rtx_getvalbcstr(rtx, a0, &len);
		if (!str)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		/* the target name contains a null character. */
		if (hawk_find_bchar_in_bchars(str, len, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

		rx = HAWK_CHMOD(str, (sys_mode_t)mode);
		if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);

	done:
		if (str) hawk_rtx_freevalbcstr(rtx, a0, str);
	}
#endif

	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}


static int fnc_mkdir (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* a0;
	hawk_int_t rx;
	hawk_int_t mode = DEFAULT_MODE;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	a0 = hawk_rtx_getarg(rtx, 0);

	if (hawk_rtx_getnargs(rtx) >= 2)
	{
		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &mode) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
			return 0;
		}
		if (mode < 0) mode = DEFAULT_MODE;
	}

	if (!is_sys_mode_valid(mode))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("file mode out of range"));
		hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
		return 0;
	}

#if defined(_WIN32)
	{
		hawk_ooch_t* str;
		hawk_oow_t len;

		str = hawk_rtx_getvaloocstr(rtx, a0, &len);
		if (!str)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		/* the target name contains a null character. */
		if (hawk_find_oochar_in_oochars(str, len, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

		rx = (CreateDirectory(str, HAWK_NULL) == FALSE)? set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(GetLastError()), HAWK_NULL): 0;

	done:
		if (str) hawk_rtx_freevaloocstr(rtx, a0, str);
	}
#else
	{
		hawk_bch_t* str;
		hawk_oow_t len;

		str = hawk_rtx_getvalbcstr(rtx, a0, &len);
		if (!str)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		/* the target name contains a null character. */
		if (hawk_find_bchar_in_bchars(str, len, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

	#if defined(__OS2__)
		{
			APIRET rc;
			rc = DosCreateDir(str, HAWK_NULL);
			rx = (rc == NO_ERROR)? 0: set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(rc), HAWK_NULL);
		}
	#elif defined(__DOS__)
		rx = mkdir(str);
		if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
	#else
		rx = HAWK_MKDIR(str, (sys_mode_t)mode);
		if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
	#endif

	done:
		if (str) hawk_rtx_freevalbcstr(rtx, a0, str);
	}
#endif

	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_rmdir (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* a0;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	a0 = hawk_rtx_getarg(rtx, 0);

#if defined(_WIN32)
	{
		hawk_ooch_t* str;
		hawk_oow_t len;

		str = hawk_rtx_getvaloocstr(rtx, a0, &len);
		if (!str)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		/* the target name contains a null character. */
		if (hawk_find_oochar_in_oochars(str, len, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

		rx = (RemoveDirectory(str) == FALSE)? set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(GetLastError()), HAWK_NULL): 0;

	done:
		if (str) hawk_rtx_freevaloocstr(rtx, a0, str);
	}
#else
	{
		hawk_bch_t* str;
		hawk_oow_t len;

		str = hawk_rtx_getvalbcstr(rtx, a0, &len);
		if (!str)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		/* the target name contains a null character. */
		if (hawk_find_bchar_in_bchars(str, len, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

		#if defined(__OS2__)
		{
			APIRET rc;
			rc = DosDeleteDir(str);
			rx = (rc == NO_ERROR)? 0: set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(rc), HAWK_NULL);
		}
		#elif defined(__DOS__)
			rx = rmdir(str);
			if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
		#else
			rx = HAWK_RMDIR(str);
			if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
		#endif

	done:
		if (str) hawk_rtx_freevalbcstr(rtx, a0, str);
	}
#endif

	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/* ------------------------------------------------------------ */

static int fnc_unlink (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* a0;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	a0 = hawk_rtx_getarg(rtx, 0);

#if defined(_WIN32)
	{
		hawk_ooch_t* str;
		hawk_oow_t len;

		str = hawk_rtx_getvaloocstr(rtx, a0, &len);
		if (!str)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		/* the target name contains a null character. */
		if (hawk_find_oochar_in_oochars(str, len, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

		rx = (DeleteFile(str) == FALSE)? set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(GetLastError()), HAWK_NULL): 0;

	done:
		if (str) hawk_rtx_freevaloocstr(rtx, a0, str);
	}
#else
	{
		hawk_bch_t* str;
		hawk_oow_t len;

		str = hawk_rtx_getvalbcstr(rtx, a0, &len);
		if (!str)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		/* the target name contains a null character. */
		if (hawk_find_bchar_in_bchars(str, len, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

		#if defined(__OS2__)
		{
			APIRET rc;
			rc = DosDelete(str);
			rx = (rc == NO_ERROR)? 0: set_error_on_sys_list(rtx, sys_list, hawk_syserr_to_errnum(rc), HAWK_NULL);
		}
		#elif defined(__DOS__)
			rx = unlink(str);
			if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
		#else
			rx = HAWK_UNLINK(str);
			if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
		#endif

	done:
		if (str) hawk_rtx_freevalbcstr(rtx, a0, str);
	}
#endif

	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_symlink (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* a0, * a1;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	a0 = hawk_rtx_getarg(rtx, 0);
	a1 = hawk_rtx_getarg(rtx, 1);

#if defined(_WIN32)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__OS2__)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__DOS__)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#else
	{
		hawk_bch_t* str1, * str2;
		hawk_oow_t len1, len2;

		str1 = hawk_rtx_getvalbcstr(rtx, a0, &len1);
		str2 = hawk_rtx_getvalbcstr(rtx, a1, &len2);
		if (!str1 || !str2)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		if (hawk_find_bchar_in_bchars(str1, len1, '\0') || hawk_find_bchar_in_bchars(str2, len2, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

		rx = HAWK_SYMLINK(str1, str2);
		if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
	done:
		if (str2) hawk_rtx_freevalbcstr(rtx, a1, str2);
		if (str1) hawk_rtx_freevalbcstr(rtx, a0, str1);
	}
#endif

	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/* ------------------------------------------------------------ */
static int fnc_stat (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* a0;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	a0 = hawk_rtx_getarg(rtx, 0);

#if defined(_WIN32)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__OS2__)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__DOS__)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#else
	{
		hawk_bch_t* str1;
		hawk_oow_t len1;
		hawk_val_t* tmp;
		hawk_stat_t stbuf;
		hawk_val_map_data_t md[13];
		hawk_flt_t atime_f, mtime_f, ctime_f;
		int x, err;

		str1 = hawk_rtx_getvalbcstr(rtx, a0, &len1);
		if (!str1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		if (hawk_find_bchar_in_bchars(str1, len1, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			hawk_rtx_freevalbcstr(rtx, a0, str1);
			goto done;
		}

		rx = HAWK_STAT(str1, &stbuf);
		err = errno; /* path cleanup may change errno through the memory manager */
		hawk_rtx_freevalbcstr(rtx, a0, str1);
		if (rx <= -1)
		{
			errno = err;
			rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
			goto done;
		}

		HAWK_MEMSET(md, 0, HAWK_SIZEOF(md));

		md[0].key.ptr = HAWK_T("dev");
		md[0].key.len = 3;
		md[0].type = HAWK_VAL_MAP_DATA_INT;
		md[0].type_size = HAWK_SIZEOF(stbuf.st_dev);
		md[0].vptr = &stbuf.st_dev;

		md[1].key.ptr = HAWK_T("ino");
		md[1].key.len = 3;
		md[1].type = HAWK_VAL_MAP_DATA_INT;
		md[1].type_size = HAWK_SIZEOF(stbuf.st_ino);
		md[1].vptr = &stbuf.st_ino;

		md[2].key.ptr = HAWK_T("size");
		md[2].key.len = 4;
		md[2].type = HAWK_VAL_MAP_DATA_INT;
		md[2].type_size = HAWK_SIZEOF(stbuf.st_size);
		md[2].vptr = &stbuf.st_size;

		md[3].key.ptr = HAWK_T("mode");
		md[3].key.len = 4;
		md[3].type = HAWK_VAL_MAP_DATA_INT;
		md[3].type_size = HAWK_SIZEOF(stbuf.st_mode);
		md[3].vptr = &stbuf.st_mode;

		md[4].key.ptr = HAWK_T("nlink");
		md[4].key.len = 5;
		md[4].type = HAWK_VAL_MAP_DATA_INT;
		md[4].type_size = HAWK_SIZEOF(stbuf.st_nlink);
		md[4].vptr = &stbuf.st_nlink;

		md[5].key.ptr = HAWK_T("uid");
		md[5].key.len = 3;
		md[5].type = HAWK_VAL_MAP_DATA_INT;
		md[5].type_size = HAWK_SIZEOF(stbuf.st_uid);
		md[5].vptr = &stbuf.st_uid;

		md[6].key.ptr = HAWK_T("gid");
		md[6].key.len = 3;
		md[6].type = HAWK_VAL_MAP_DATA_INT;
		md[6].type_size = HAWK_SIZEOF(stbuf.st_gid);
		md[6].vptr = &stbuf.st_gid;

		md[7].key.ptr = HAWK_T("rdev");
		md[7].key.len = 4;
		md[7].type = HAWK_VAL_MAP_DATA_INT;
		md[7].type_size = HAWK_SIZEOF(stbuf.st_rdev);
		md[7].vptr = &stbuf.st_rdev;

		md[8].key.ptr = HAWK_T("blksize");
		md[8].key.len = 7;
		md[8].type = HAWK_VAL_MAP_DATA_INT;
		md[8].type_size = HAWK_SIZEOF(stbuf.st_blksize);
		md[8].vptr = &stbuf.st_blksize;

		md[9].key.ptr = HAWK_T("blocks");
		md[9].key.len = 6;
		md[9].type = HAWK_VAL_MAP_DATA_INT;
		md[9].type_size = HAWK_SIZEOF(stbuf.st_blocks);
		md[9].vptr = &stbuf.st_blocks;

		md[10].key.ptr = HAWK_T("atime");
		md[10].key.len = 5;
	#if defined(HAVE_STRUCT_STAT_ST_MTIM_TV_NSEC)
		md[10].type = HAWK_VAL_MAP_DATA_FLT;
		atime_f = (hawk_flt_t)stbuf.st_atim.tv_sec + ((hawk_flt_t)stbuf.st_atim.tv_nsec / HAWK_NSECS_PER_SEC);
		md[10].vptr = &atime_f;
	#else
		md[10].type = HAWK_VAL_MAP_DATA_INT;
		md[10].type_size = HAWK_SIZEOF(stbuf.st_atime);
		md[10].vptr = &stbuf.st_atime;
	#endif

		md[11].key.ptr = HAWK_T("mtime");
		md[11].key.len = 5;
	#if defined(HAVE_STRUCT_STAT_ST_MTIM_TV_NSEC)
		md[11].type = HAWK_VAL_MAP_DATA_FLT;
		mtime_f = (hawk_flt_t)stbuf.st_mtim.tv_sec + ((hawk_flt_t)stbuf.st_mtim.tv_nsec / HAWK_NSECS_PER_SEC);
		md[11].vptr = &mtime_f;
	#else
		md[11].type = HAWK_VAL_MAP_DATA_INT;
		md[11].type_size = HAWK_SIZEOF(stbuf.st_mtime);
		md[11].vptr = &stbuf.st_mtime;
	#endif

		md[12].key.ptr = HAWK_T("ctime");
		md[12].key.len = 5;
	#if defined(HAVE_STRUCT_STAT_ST_MTIM_TV_NSEC)
		md[12].type = HAWK_VAL_MAP_DATA_FLT;
		ctime_f = (hawk_flt_t)stbuf.st_ctim.tv_sec + ((hawk_flt_t)stbuf.st_ctim.tv_nsec / HAWK_NSECS_PER_SEC);
		md[12].vptr = &ctime_f;
	#else
		md[12].type = HAWK_VAL_MAP_DATA_INT;
		md[12].type_size = HAWK_SIZEOF(stbuf.st_ctime);
		md[12].vptr = &stbuf.st_ctime;
	#endif

		tmp = hawk_rtx_makemapvalwithdata(rtx, md, HAWK_COUNTOF(md));
		if (!tmp) goto fail;

		hawk_rtx_refupval_inline(rtx, tmp);
		x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), tmp);
		hawk_rtx_refdownval_inline(rtx, tmp);
		if (x <= -1)
		{
		fail:
			rx = copy_error_to_sys_list(rtx, sys_list);
		}
		else
		{
			rx = ERRNUM_TO_RC(HAWK_ENOERR);
		}
	}
done:
#endif
	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

#if 0
TODO: fnc_utime
static int fnc_utime (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* a0;
	hawk_int_t rx;
	hawk_int_t mode = DEFAULT_MODE;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	a0 = hawk_rtx_getarg(rtx, 0);

	if (hawk_rtx_getnargs(rtx) >= 2 && (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &mode) <= -1 || mode < 0)) mode = DEFAULT_MODE;

#if defined(_WIN32)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__OS2__)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#elif defined(__DOS__)
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#else
	{
		hawk_bch_t* str;
		hawk_oow_t len;

		str = hawk_rtx_getvalbcstr(rtx, a0, &len);
		if (!str)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		/* the target name contains a null character. */
		if (hawk_find_bchar_in_bchars(str, len, '\0'))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

	#if defined(HAVE_UTIMENSAT)
		/* TODO: */
	#else
		{
			struct timeval tv[2];

			tv[0].tv_sec = xxx;
			tv[1].tv_sec = xxx;
			tv[1].tv_sec = xxx;
			tv[1].tv_sec = xxx;

			rx = utimes(str, tv);
			if (rx <= -1) rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
		}
	#endif

	done:
		if (str) hawk_rtx_freevalbcstr(rtx, a0, str);
	}
#endif

	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}
#endif

/* ------------------------------------------------------------ */

static int fnc_openmux (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
#if defined(USE_MUX)
	{
		hawk_mux_t* mux;
		hawk_errinf_t errinf;
		sys_node_t* node;

		mux = hawk_mux_open(hawk_rtx_getmmgr(rtx), 0, hawk_rtx_getcmgr(rtx), HAWK_MUX_BACKEND_AUTO, &errinf);
		if (!mux) rx = set_error_on_sys_list(rtx, sys_list, errinf.num, HAWK_T("%s"), errinf.msg);
		else
		{
			node = new_sys_node_mux(rtx, sys_list, mux);
			if (node) rx = node->id;
			else
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				hawk_mux_close(mux, HAWK_NULL);
			}
		}
	}
#else
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
#endif
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_closemux (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx = ERRNUM_TO_RC(HAWK_ENOERR);

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_MUX, &rx);

	if (sys_node) rx = free_sys_node(rtx, sys_list, sys_node, 1);

	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

#if defined(USE_MUX)
static HAWK_INLINE int ctl_mux_for_fnc (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi, mux_ctl_cmd_t cmd)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node, * sys_node2;
	hawk_int_t rx = ERRNUM_TO_RC(HAWK_ENOERR);

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(
		rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_MUX, &rx); /* multiplexer itself */

	if (sys_node)
	{
		sys_node2 = get_sys_list_node_with_arg(
			rtx, sys_list, hawk_rtx_getarg(rtx, 1),
			SYS_NODE_DATA_TYPE_FILE | SYS_NODE_DATA_TYPE_SCK, &rx); /* handle to the target */
		if (sys_node2)
		{
			hawk_mux_evt_t ev;
			hawk_mux_hnd_t evfd;
			int kernel_cmd;
			hawk_int_t flags = 0;

			if (cmd == MUX_CTL_DEL)
			{
				if (!(sys_node2->ctx.flags & SYS_NODE_DATA_FLAG_IN_MUX) || sys_node2->ctx.u.file.mux != sys_node)
				{
					rx = set_error_on_sys_list(rtx, sys_list, HAWK_EPERM, HAWK_T("not in mux"));
					goto done;
				}
				if (del_from_mux(rtx, sys_node2, 1) <= -1)
					rx = copy_mux_error_to_sys_list(rtx, sys_list, sys_node->ctx.u.mux.mux, HAWK_T("unable to delete multiplexer registration"));
				goto done;
			}
			else
			{
				hawk_int_t events;

				if (cmd == MUX_CTL_ADD && hawk_rtx_getnargs(rtx) >= 4)
				{
					if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 3), &flags) <= -1)
					{
						rx = copy_error_to_sys_list(rtx, sys_list);
						goto done;
					}
					if (flags < 0 || (flags & ~(hawk_int_t)MUX_FLAG_NOAUTODEL))
					{
						rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("unsupported multiplexer flags"));
						goto done;
					}
				}

				if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &events) <= -1)
				{
					rx = copy_error_to_sys_list(rtx, sys_list);
					goto done;
				}

				if ((HAWK_SIZEOF(hawk_int_t) > HAWK_SIZEOF(hawk_uint32_t) && events < 0) ||
				    (events >= 0 && (hawk_uintmax_t)events > (hawk_uintmax_t)HAWK_TYPE_MAX(hawk_uint32_t)))
				{
					rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("multiplexer events out of range"));
					goto done;
				}

				ev.mask = (hawk_uint32_t)events;
				ev.mask &= ~(hawk_uint32_t)0x80000000; /* disable edge trigger if set */

				if (cmd == MUX_CTL_MOD)
				{
					if (!(sys_node2->ctx.flags & SYS_NODE_DATA_FLAG_IN_MUX) || sys_node2->ctx.u.file.mux != sys_node)
					{
						/* not in the multiplxer or not in the right multiplexer */
						rx = set_error_on_sys_list(rtx, sys_list, HAWK_EPERM, HAWK_T("not in mux"));
						goto done;
					}
				}
				else
				{
					if (sys_node2->ctx.flags & SYS_NODE_DATA_FLAG_IN_MUX)
					{
						/* in actual operating systems, a file descriptor can
						 * be watched under multiple I/O multiplexers. but this
						 * implementation only allows 1 multiplexer for each
						 * file descriptor for simplicity */
						rx = set_error_on_sys_list(rtx, sys_list, HAWK_EPERM, HAWK_T("already in mux"));
						goto done;
					}
				}
			}

			if (sys_node->ctx.u.mux.rebuild_pending && rebuild_mux(sys_node) <= -1)
			{
				rx = copy_mux_error_to_sys_list(rtx, sys_list, sys_node->ctx.u.mux.mux, HAWK_T("unable to rebuild multiplexer"));
				goto done;
			}

			if (cmd == MUX_CTL_ADD)
			{
				if ((hawk_uintmax_t)sys_node2->id > HAWK_TYPE_MAX(hawk_uint32_t))
				{
					rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOMEM, HAWK_T("multiplexer registration id out of range"));
					goto done;
				}

				/* a new generation tells this registration apart from earlier
				 * ones that used the same node id. let it wrap around but skip 0
				 * which is reserved for a cleared event. see resolve_mux_token()
				 * for why the wraparound is safe in practice. */
				if (++sys_list->ctx.mux_generation == 0) sys_list->ctx.mux_generation = 1;

				/* high 32 bits to store registration generation
				 * low 32 bits for actual id */
				HAWK_MUX_TOKEN_SET(ev.token, sys_list->ctx.mux_generation, sys_node2->id);
			}
			else ev.token = sys_node2->ctx.u.file.mux_token;

			switch (sys_node2->ctx.type)
			{
				case SYS_NODE_DATA_TYPE_FILE:
				case SYS_NODE_DATA_TYPE_SCK:
				#if defined(_WIN32)
					if (sys_node2->ctx.type != SYS_NODE_DATA_TYPE_SCK)
					{
						rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_T("Windows mux requires a socket"));
						goto done;
					}
				#endif
					evfd = SYS_NODE_SOCKET(sys_node2);
					break;

				default:
					/* internal error */
					rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINTERN, HAWK_NULL);
					goto done;
			}

			kernel_cmd = (cmd == MUX_CTL_MOD && !sys_node2->ctx.u.file.mux_registered)? MUX_CTL_ADD: cmd;
			if (hawk_mux_ctl(sys_node->ctx.u.mux.mux, (hawk_mux_cmd_t)kernel_cmd, evfd, ev.mask, ev.token) <= -1)
			{
				rx = copy_mux_error_to_sys_list(rtx, sys_list, sys_node->ctx.u.mux.mux, HAWK_NULL);
			}
			else
			{
				sys_node2->ctx.u.file.mux_armed = 1;
				sys_node2->ctx.u.file.mux_registered = 1;
				switch (sys_node2->ctx.type)
				{
					case SYS_NODE_DATA_TYPE_FILE:
					case SYS_NODE_DATA_TYPE_SCK:
						switch (cmd)
						{
							case MUX_CTL_ADD:
								if (flags & MUX_FLAG_NOAUTODEL) sys_node2->ctx.flags |= SYS_NODE_DATA_FLAG_MUX_NOAUTODEL;
								sys_node2->ctx.u.file.mux_token = ev.token;
								sys_node2->ctx.u.file.mux_events = ev.mask;
								chain_sys_node_to_mux_node (sys_node, sys_node2);
								break;
							case MUX_CTL_MOD:
								sys_node2->ctx.u.file.mux_events = ev.mask;
								break;

							default:
								rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINTERN, HAWK_NULL);
								goto done;
						}
						break;

					default:
						/* internal error */
						rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINTERN, HAWK_NULL);
						goto done;
				}

			}
		}
	}

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}
#endif

static int fnc_addtomux (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
#if defined(USE_MUX)
	return ctl_mux_for_fnc(rtx, fi, MUX_CTL_ADD);
#else
	sys_list_t* sys_list;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
#endif
}

static int fnc_delfrommux (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
#if defined(USE_MUX)
	return ctl_mux_for_fnc(rtx, fi, MUX_CTL_DEL);
#else
	sys_list_t* sys_list;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
#endif
}

static int fnc_modinmux (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
#if defined(USE_MUX)
	return ctl_mux_for_fnc(rtx, fi, MUX_CTL_MOD);
#else
	sys_list_t* sys_list;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
#endif
}

static int fnc_waitonmux (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
#if defined(USE_MUX)
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx = ERRNUM_TO_RC(HAWK_ENOERR);

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_MUX, &rx);

	if (sys_node)
	{
		sys_node_data_mux_t* mux_data = &sys_node->ctx.u.mux;
		hawk_ntime_t tmout;

		if (val_to_ntime(rtx, hawk_rtx_getarg(rtx, 1), &tmout) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
		if (tmout.sec >= 0 && (tmout.sec > HAWK_TYPE_MAX(int) / HAWK_MSECS_PER_SEC ||
		         (tmout.sec == HAWK_TYPE_MAX(int) / HAWK_MSECS_PER_SEC &&
		          HAWK_NSEC_TO_MSEC(tmout.nsec) > HAWK_TYPE_MAX(int) % HAWK_MSECS_PER_SEC)))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("mux timeout too large"));
			goto done;
		}

		if (mux_data->x_evt_max == 0 || mux_data->x_evt_max < mux_data->x_count)
		{
			hawk_mux_evt_t* tmp;

			tmp = hawk_rtx_reallocmem(rtx, mux_data->x_evt, HAWK_SIZEOF(*tmp) * HAWK_ALIGN(mux_data->x_count + 1, 64));
			if (HAWK_UNLIKELY(!tmp))
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				goto done;
			}

			mux_data->x_evt_max = HAWK_ALIGN(mux_data->x_count + 1, 64);
			mux_data->x_evt = tmp;
		}

		/* once this function is called, invalid the exising event data regardless of success or failure */
		mux_data->x_evt_count = 0;

		if (mux_data->rebuild_pending && rebuild_mux(sys_node) <= -1)
		{
			rx = copy_mux_error_to_sys_list(rtx, sys_list, sys_node->ctx.u.mux.mux, HAWK_T("unable to rebuild multiplexer"));
			goto done;
		}

		if ((rx = hawk_mux_wait(mux_data->mux, mux_data->x_evt, mux_data->x_evt_max, tmout.sec < 0? HAWK_NULL: &tmout)) <= -1)
		{
			rx = copy_mux_error_to_sys_list(rtx, sys_list, mux_data->mux, HAWK_NULL);
		}
		else
		{
			hawk_oow_t i, count = 0;

			for (i = 0; i < (hawk_oow_t)rx; i++)
			{
				sys_node_t* node = resolve_mux_token(sys_list, sys_node, mux_data->x_evt[i].token);

				if (node)
				{
					if (node->ctx.u.file.mux_events & HAWK_MUX_ONESHOT) node->ctx.u.file.mux_armed = 0;
					if (count != i) mux_data->x_evt[count] = mux_data->x_evt[i];
					count++;
				}
				else mux_data->rebuild_pending = 1;
			}
			mux_data->x_evt_count = count;
			rx = count;
		}
	}

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
#else
	sys_list_t* sys_list;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
#endif
}

static int fnc_getmuxevt (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
#if defined(USE_MUX)
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx = ERRNUM_TO_RC(HAWK_ENOERR);

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_MUX, &rx);

	if (sys_node)
	{
		sys_node_data_mux_t* mux_data = &sys_node->ctx.u.mux;
		sys_node_t* file_node;
		hawk_int_t index;
		int x;

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &index) <= -1)
		{
		fail:
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		if (index < 0 || index >= mux_data->x_evt_count)
		{
			/* invalid index */
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
			goto done;
		}

		file_node = resolve_mux_token(sys_list, sys_node, mux_data->x_evt[index].token);
		if (!file_node)
		{
			/* has it been closed before it's retrieved with sys::getmuxevt()? */
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOENT, HAWK_NULL);
			goto done;
		}

		HAWK_ASSERT(HAWK_IN_INT_RANGE(file_node->id));
		HAWK_ASSERT(HAWK_IN_INT_RANGE(mux_data->x_evt[index].mask));
		x = set_sys_output_pair(rtx,
			(hawk_val_ref_t*)hawk_rtx_getarg(rtx, 2), file_node->id,
			(hawk_val_ref_t*)hawk_rtx_getarg(rtx, 3), mux_data->x_evt[index].mask);
		if (x <= -1) goto fail;
	}

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
#else
	sys_list_t* sys_list;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOIMPL, HAWK_NULL);
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
#endif
}

/* ------------------------------------------------------------ */

static hawk_int_t parse_sys_skad (hawk_rtx_t* rtx, sys_list_t* sys_list, const hawk_ooch_t* addr, hawk_oow_t len, hawk_skad_t* skad)
{
	/* this function accepts textual addresses, including @-prefixed Unix paths. */
	if (hawk_find_oochar_in_oochars(addr, len, '\0'))
		return set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("socket address contains '\\0'"));
	if (hawk_gem_oocharstoskad(hawk_rtx_getgem(rtx), addr, len, skad) <= -1)
		return copy_error_to_sys_list(rtx, sys_list);
	return 0;
}

static int fnc_sockaddrdom (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_val_t* a0;
	hawk_ooch_t* addr;
	hawk_oow_t len;
	hawk_skad_t skad;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;

	a0 = hawk_rtx_getarg(rtx, 0);
	addr = hawk_rtx_getvaloocstr(rtx, a0, &len);
	if (addr)
	{
		rx = parse_sys_skad(rtx, sys_list, addr, len, &skad);
		if (rx >= 0)
		{
			rx = hawk_skad_get_family(&skad);
		}

		hawk_rtx_freevaloocstr(rtx, a0, addr);
	}
	else
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
	}

	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_socket (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	hawk_int_t rx, domain = 0, type = 0, proto = 0;
	sys_socket_t fd;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;

	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &domain) <= -1 ||
	    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &type) <= -1 ||
	    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &proto) <= -1)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}

	if ((hawk_intmax_t)domain < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
	    (hawk_intmax_t)domain > (hawk_intmax_t)HAWK_TYPE_MAX(int))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("socket domain out of range"));
		goto done;
	}
	if ((hawk_intmax_t)type < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
	    (hawk_intmax_t)type > (hawk_intmax_t)HAWK_TYPE_MAX(int))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("socket type out of range"));
		goto done;
	}
	if ((hawk_intmax_t)proto < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
	    (hawk_intmax_t)proto > (hawk_intmax_t)HAWK_TYPE_MAX(int))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("socket protocol out of range"));
		goto done;
	}
	if (domain < 0) domain = 0;
	if (type < 0) type = 0;
	if (proto < 0) proto = 0;

/* TOOD: SOCK_CLOEXEC, SOCK_NONBLOCK */
	fd = socket((int)domain, (int)type, (int)proto);
	if (fd != SYS_INVALID_SOCKET)
	{
		sys_node_t* new_node;

		new_node = new_sys_node_sck(rtx, sys_list, fd);
		if (!new_node)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			close_sys_socket(fd);
		}
		else
		{
			rx = new_node->id;
			HAWK_ASSERT(rx >= 0);
		}
	}
	else
	{
		rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_NULL);
	}

done:
	HAWK_ASSERT(HAWK_IN_INT_RANGE(rx));
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_connect (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_SCK, &rx);
	if (sys_node)
	{
		hawk_val_t* a1;
		hawk_ooch_t* addr;
		hawk_oow_t len;
		hawk_skad_t skad;

		a1 = hawk_rtx_getarg(rtx, 1);
		addr = hawk_rtx_getvaloocstr(rtx, a1, &len);
		if (addr)
		{
			rx = parse_sys_skad(rtx, sys_list, addr, len, &skad);
			if (rx < 0)
			{
				hawk_rtx_freevaloocstr(rtx, a1, addr);
				goto done;
			}

			hawk_rtx_freevaloocstr(rtx, a1, addr);
			rx = connect(SYS_NODE_SOCKET(sys_node), (struct sockaddr*)&skad, hawk_skad_get_size(&skad));
			if (rx <= -1)
			{
				rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_NULL);
				goto done;
			}
		}
		else
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
		}
	}

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int format_sys_peer_address (hawk_rtx_t* rtx, hawk_skad_t* skad, hawk_sklen_t addrlen, hawk_ooch_t* buf, hawk_oow_t capa)
{
	hawk_oow_t len = (hawk_oow_t)addrlen;

	/* ignore any storage beyond the address actually returned by the OS. */

	if (len < HAWK_SIZEOF(*skad)) HAWK_MEMSET((hawk_uint8_t*)skad + len, 0, HAWK_SIZEOF(*skad) - len);
	if (len < HAWK_OFFSETOF(struct sockaddr, sa_family) + HAWK_SIZEOF(((struct sockaddr*)skad)->sa_family))
	{
		buf[0] = '\0';
		return 0;
	}

#if (HAWK_SIZEOF_STRUCT_SOCKADDR_UN > 0)
	if (hawk_skad_get_family(skad) == HAWK_AF_UNIX)
	{
		struct sockaddr_un* un = (struct sockaddr_un*)skad;
		const hawk_bch_t* nul;
		hawk_oow_t offset = HAWK_OFFSETOF(struct sockaddr_un, sun_path);

		len = (len > offset)? len - offset: 0;
		if (len > HAWK_SIZEOF(un->sun_path)) len = HAWK_SIZEOF(un->sun_path);

		nul = hawk_find_bchar_in_bchars(un->sun_path, len, '\0');
		if (nul) len = nul - un->sun_path;

	#if defined(HAWK_OOCH_IS_UCH)
		{
			hawk_oow_t outlen = capa - 1;
			if (hawk_gem_convbtouchars(hawk_rtx_getgem(rtx), un->sun_path, &len, buf, &outlen, 1) <= -1) return -1;
			buf[outlen] = '\0';
		}
	#else
		if (len >= capa) len = capa - 1;
		hawk_copy_bchars(buf, un->sun_path, len);
		buf[len] = '\0';
	#endif

		return 0;
	}
#endif

	hawk_gem_skadtooocstr(hawk_rtx_getgem(rtx), skad, buf, capa, HAWK_SKAD_TO_OOCSTR_ADDR | HAWK_SKAD_TO_OOCSTR_PORT);
	return 0;
}


/*
 * sys:recvfrom(x, buf [, reqsize[, fromaddr]])
 */
static int fnc_recvfrom (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;
	hawk_int_t reqsize = 8192;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_FILE | SYS_NODE_DATA_TYPE_SCK, &rx);
	if (sys_node)
	{
		hawk_skad_t skad;
		hawk_sklen_t addrlen;
	#if defined(_WIN32)
		if (sys_node->ctx.type != SYS_NODE_DATA_TYPE_SCK)
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("not a socket handle"));
			goto done;
		}
	#endif

		if (hawk_rtx_getnargs(rtx) >= 3 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &reqsize) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
		if (reqsize <= 0) reqsize = 8192;
		if (reqsize > HAWK_INT_MAX) reqsize = HAWK_INT_MAX;
	#if defined(_WIN32)
		if (reqsize > HAWK_TYPE_MAX(int)) reqsize = HAWK_TYPE_MAX(int);
	#endif

		if (reqsize > sys_node->ctx.u.file.readbuf_capa)
		{
			hawk_bch_t* tmp = hawk_rtx_reallocmem(rtx, sys_node->ctx.u.file.readbuf, reqsize);
			if (HAWK_UNLIKELY(!tmp))
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				goto done;
			}
			sys_node->ctx.u.file.readbuf = tmp;
			sys_node->ctx.u.file.readbuf_capa = reqsize;
		}

		HAWK_MEMSET(&skad, 0, HAWK_SIZEOF(skad));
		addrlen = HAWK_SIZEOF(skad);
		/* The receive reuses the residue buffer. Winsock can overwrite it
		 * with partial data before returning WSAEMSGSIZE, so discard residue
		 * before the OS call even if that call fails. */
		sys_node->ctx.u.file.readbuf_len = 0;
		rx = recvfrom(SYS_NODE_SOCKET(sys_node), sys_node->ctx.u.file.readbuf, reqsize, 0, (struct sockaddr*)&skad, &addrlen);
		if (rx <= -1)
		{
			rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_T("unable to read"));
			goto done;
		}
		else
		{
			hawk_val_t* sv;
			int x;

			sv = hawk_rtx_makembsvalwithbchars(rtx, sys_node->ctx.u.file.readbuf, rx);
			if (!sv)
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				goto done;
			}

			hawk_rtx_refupval_inline(rtx, sv);
			if (hawk_rtx_getnargs(rtx) >= 4)
			{
				hawk_val_t* peer;

				/* prepare the peer before publishing either output. the datagram
				 * has already been consumed even if value assignment fails. */
				if (format_sys_peer_address(rtx, &skad, addrlen, sys_list->ctx.skadbuf[0], HAWK_COUNTOF(sys_list->ctx.skadbuf[0])) <= -1)
				{
					hawk_rtx_refdownval_inline(rtx, sv);
					rx = copy_error_to_sys_list(rtx, sys_list);
					goto done;
				}
				peer = hawk_rtx_makestrvalwithoocstr(rtx, sys_list->ctx.skadbuf[0]);
				if (HAWK_UNLIKELY(!peer))
				{
					hawk_rtx_refdownval_inline(rtx, sv);
					rx = copy_error_to_sys_list(rtx, sys_list);
					goto done;
				}
				hawk_rtx_refupval_inline(rtx, peer);
				x = hawk_rtx_setrefvalpair(rtx,
					(hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), sv,
					(hawk_val_ref_t*)hawk_rtx_getarg(rtx, 3), peer);
				hawk_rtx_refdownval_inline(rtx, peer);
			}
			else
			{
				x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 1), sv);
			}
			hawk_rtx_refdownval_inline(rtx, sv);
			if (x <= -1)
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				goto done;
			}
		}
	}

done:
	/* the value in 'rx' never exceeds HAWK_INT_MAX as 'reqsize' has been limited to
	 * it before the call to 'read'. so it's safe not to check the result of hawk_rtx_makeintval_inline() */
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_sendto (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;
	hawk_val_t* retv;

	hawk_skad_t skad;
	struct sockaddr* sa = HAWK_NULL;
	hawk_oow_t salen = 0;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_SCK, &rx);
	if (sys_node)
	{
		hawk_bch_t* dptr;
		hawk_oow_t dlen;
		hawk_val_t* a1;

		if (hawk_rtx_getnargs(rtx) >= 3)
		{
			hawk_val_t* a2;
			hawk_ooch_t* addr;
			hawk_oow_t len;

			a2 = hawk_rtx_getarg(rtx, 2);
			addr = hawk_rtx_getvaloocstr(rtx, a2, &len);
			if (!addr)
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				goto done;
			}

			rx = parse_sys_skad(rtx, sys_list, addr, len, &skad);
			if (rx < 0)
			{
				hawk_rtx_freevaloocstr(rtx, a2, addr);
				goto done;
			}
			hawk_rtx_freevaloocstr(rtx, a2, addr);

			sa = (struct sockaddr*)&skad;
			salen = hawk_skad_get_size(&skad);
		}

		a1 = hawk_rtx_getarg(rtx, 1);
		dptr = hawk_rtx_getvalbcstr(rtx, a1, &dlen);
		if (dptr)
		{
		#if defined(_WIN32)
			if (dlen > HAWK_TYPE_MAX(int))
			{
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("datagram too large"));
				hawk_rtx_freevalbcstr(rtx, a1, dptr);
				goto done;
			}
		#endif
			rx = sendto(SYS_NODE_SOCKET(sys_node), dptr, dlen, 0, sa, salen);
			if (rx <= -1) rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_NULL);
			hawk_rtx_freevalbcstr(rtx, a1, dptr);
		}
		else
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
		}
	}

done:
	retv = hawk_rtx_makeintval_inline(rtx, rx);
	if (!retv) return -1; /* hard failure. unable to make a return value */
	hawk_rtx_setretval(rtx, retv);
	return 0;
}


static int fnc_shutdown (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_SCK, &rx);
	if (sys_node)
	{
		hawk_int_t how = 0;

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &how) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
		if ((hawk_intmax_t)how < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
		    (hawk_intmax_t)how > (hawk_intmax_t)HAWK_TYPE_MAX(int))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("shutdown mode out of range"));
			goto done;
		}
		if (how < 0) how = 0;

		rx = shutdown(SYS_NODE_SOCKET(sys_node), (int)how);
		if (rx <= -1) rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_NULL);
	}

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}


static int fnc_bind (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_SCK, &rx);
	if (sys_node)
	{
		hawk_val_t* a1;
		hawk_ooch_t* addr;
		hawk_oow_t len;
		hawk_skad_t skad;

		a1 = hawk_rtx_getarg(rtx, 1);
		addr = hawk_rtx_getvaloocstr(rtx, a1, &len);
		if (!addr)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		rx = parse_sys_skad(rtx, sys_list, addr, len, &skad);
		if (rx < 0)
		{
			hawk_rtx_freevaloocstr(rtx, a1, addr);
			goto done;
		}
		hawk_rtx_freevaloocstr(rtx, a1, addr);

		rx = bind(SYS_NODE_SOCKET(sys_node), (struct sockaddr*)&skad, hawk_skad_get_size(&skad));
		if (rx <= -1) rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_NULL);
	}

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_listen (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_SCK, &rx);
	if (sys_node)
	{
		hawk_int_t backlog = 0;

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &backlog) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
		if ((hawk_intmax_t)backlog < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
		    (hawk_intmax_t)backlog > (hawk_intmax_t)HAWK_TYPE_MAX(int))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("listen backlog out of range"));
			goto done;
		}
		if (backlog < 0) backlog = 0;

		rx = listen(SYS_NODE_SOCKET(sys_node), (int)backlog);
		if (rx <= -1) rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_NULL);
	}

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/* sys::accept (s, flags, from); */
static int fnc_accept (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_SCK, &rx);
	if (sys_node)
	{
		hawk_skad_t skad;
		hawk_sklen_t addrlen;
		sys_node_t* new_node;
	#if defined(HAVE_ACCEPT4)
		sys_socket_t fd;
	#else
		sys_socket_t fd;
		int fd_flags;
	#endif
		hawk_int_t flags = 0;

		if (hawk_rtx_getnargs(rtx) >= 2 && hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &flags) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
		if ((hawk_intmax_t)flags < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
		    (hawk_intmax_t)flags > (hawk_intmax_t)HAWK_TYPE_MAX(int))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("accept flags out of range"));
			goto done;
		}
		if (flags < 0) flags = 0;

		HAWK_MEMSET(&skad, 0, HAWK_SIZEOF(skad));
		addrlen = HAWK_SIZEOF(skad);
	#if defined(HAVE_ACCEPT4)
		fd = accept4(SYS_NODE_SOCKET(sys_node), (struct sockaddr*)&skad, &addrlen, (int)flags);
	#else
		{
			int supported_flags = 0;

		#if defined(F_GETFD) && defined(F_SETFD) && defined(FD_CLOEXEC) && defined(SOCK_CLOEXEC)
			supported_flags |= SOCK_CLOEXEC;
		#endif
		#if defined(F_GETFL) && defined(F_SETFL) && defined(O_NONBLOCK) && defined(SOCK_NONBLOCK)
			supported_flags |= SOCK_NONBLOCK;
		#endif

			if ((int)flags & ~supported_flags)
			{
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("unsupported accept flags"));
				goto done;
			}
		}
		fd = accept(SYS_NODE_SOCKET(sys_node), (struct sockaddr*)&skad, &addrlen);
	#endif
		if (fd == SYS_INVALID_SOCKET)
		{
			rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_NULL);
			goto done;
		}

	#if defined(HAVE_ACCEPT4)
		/* nothing to do */
	#else
	#if defined(F_GETFD) && defined(F_SETFD) && defined(FD_CLOEXEC) && defined(SOCK_CLOEXEC)
		if (flags & SOCK_CLOEXEC)
		{
			fd_flags = fcntl(fd, F_GETFD, 0);
			if (fd_flags <= -1 || fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) <= -1) goto fail_with_errno;
		}
	#endif
	#if defined(F_GETFL) && defined(F_SETFL) && defined(O_NONBLOCK) && defined(SOCK_NONBLOCK)
		if (flags & SOCK_NONBLOCK)
		{
			fd_flags = fcntl(fd, F_GETFL, 0);
			if (fd_flags <= -1 || fcntl(fd, F_SETFL, fd_flags | O_NONBLOCK) <= -1) goto fail_with_errno;
		}
	#endif
	#endif

		/* allocate the wrapper before committing the caller's peer output. */
		new_node = new_sys_node_sck(rtx, sys_list, fd);
		if (HAWK_UNLIKELY(!new_node))
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			close_sys_socket(fd);
			goto done;
		}

		if (hawk_rtx_getnargs(rtx) >= 3)
		{
			hawk_val_t* sv;
			int x;

			if (format_sys_peer_address(rtx, &skad, addrlen, sys_list->ctx.skadbuf[0], HAWK_COUNTOF(sys_list->ctx.skadbuf[0])) <= -1)
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				free_sys_node(rtx, sys_list, new_node, 0);
				goto done;
			}
			sv = hawk_rtx_makestrvalwithoocstr(rtx, sys_list->ctx.skadbuf[0]);
			if (!sv)
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				free_sys_node(rtx, sys_list, new_node, 0);
				goto done;
			}

			hawk_rtx_refupval_inline(rtx, sv);
			x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 2), sv);
			hawk_rtx_refdownval_inline(rtx, sv);
			if (x <= -1)
			{
				rx = copy_error_to_sys_list(rtx, sys_list);
				free_sys_node(rtx, sys_list, new_node, 0);
				goto done;
			}
		}

		rx = new_node->id;
		HAWK_ASSERT(rx >= 0);

	#if defined(HAVE_ACCEPT4)
		/* nothing */
	#else
		goto done;

	fail_with_errno:
		rx = set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_NULL);
		close_sys_socket(fd);
	#endif
	}

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}


static int fnc_setsockopt (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	sys_list_t* sys_list;
	sys_node_t* sys_node;
	hawk_int_t rx;

	sys_list = rtx_to_sys_list(rtx, fi);
	if (HAWK_UNLIKELY(!sys_list)) return -1;
	sys_node = get_sys_list_node_with_arg(rtx, sys_list, hawk_rtx_getarg(rtx, 0), SYS_NODE_DATA_TYPE_SCK, &rx);
	if (sys_node)
	{
		hawk_int_t level, optname;
		int iv;
	#if defined(_WIN32)
		DWORD timeout_ms;
	#else
		struct timeval tv;
	#endif
		void* vptr;
		hawk_oow_t vlen;

		if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &level) <= -1 ||
		    hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &optname) <= -1)
		{
		fail:
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}

		if ((hawk_intmax_t)level < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
		    (hawk_intmax_t)level > (hawk_intmax_t)HAWK_TYPE_MAX(int) ||
		    (hawk_intmax_t)optname < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
		    (hawk_intmax_t)optname > (hawk_intmax_t)HAWK_TYPE_MAX(int))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("socket option level or name out of range"));
			goto done;
		}

		switch (optname)
		{
		/* TODO:
			case SO_BINDTODEVICE:
		*/
			case SO_BROADCAST:
			case SO_DONTROUTE:
			case SO_KEEPALIVE:
			case SO_RCVBUF:
			case SO_REUSEADDR:
		#if defined(SO_REUSEPORT)
			case SO_REUSEPORT:
		#endif
			case SO_SNDBUF:
			{
				hawk_int_t tmp;
				if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 3), &tmp) <= -1) goto fail;
				if ((hawk_intmax_t)tmp < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
				    (hawk_intmax_t)tmp > (hawk_intmax_t)HAWK_TYPE_MAX(int))
				{
					rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("socket option value out of range"));
					goto done;
				}
				iv = (int)tmp;
				vptr = &iv;
				vlen = HAWK_SIZEOF(iv);
				break;
			}

			case SO_RCVTIMEO:
			case SO_SNDTIMEO:
			{
				hawk_ntime_t tmp;
				if (val_to_ntime(rtx, hawk_rtx_getarg(rtx, 3), &tmp) <= -1) goto fail;
				if (tmp.sec < 0)
				{
					rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("negative socket timeout"));
					goto done;
				}
				if (tmp.sec == 0)
				{
					hawk_int_t lv;
					hawk_flt_t fv, minimum;
					int n;

				#if defined(_WIN32)
					minimum = (hawk_flt_t)1 / HAWK_MSECS_PER_SEC;
				#else
					minimum = (hawk_flt_t)1 / HAWK_USECS_PER_SEC;
				#endif

					n = hawk_rtx_valtonum(rtx, hawk_rtx_getarg(rtx, 3), &lv, &fv);
					if (n <= -1) goto fail;

					if (n >= 1 && fv > 0 && fv < minimum)
					{
						rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("socket timeout below platform resolution"));
						goto done;
					}
				}
			#if defined(_WIN32)
				if (tmp.sec > HAWK_TYPE_MAX(hawk_uint32_t) / HAWK_MSECS_PER_SEC ||
				    (tmp.sec == HAWK_TYPE_MAX(hawk_uint32_t) / HAWK_MSECS_PER_SEC &&
				     HAWK_NSEC_TO_MSEC(tmp.nsec) > HAWK_TYPE_MAX(hawk_uint32_t) % HAWK_MSECS_PER_SEC))
				{
					rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("socket timeout too large"));
					goto done;
				}
				timeout_ms = (DWORD)((hawk_uint32_t)tmp.sec * HAWK_MSECS_PER_SEC + HAWK_NSEC_TO_MSEC(tmp.nsec));
				vptr = &timeout_ms;
				vlen = HAWK_SIZEOF(timeout_ms);
			#else
				tv.tv_sec = tmp.sec;
				tv.tv_usec = HAWK_NSEC_TO_USEC(tmp.nsec);
				vptr = &tv;
				vlen = HAWK_SIZEOF(tv);
			#endif
				break;
			}

			default:
				rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
				goto done;
		}

		rx = setsockopt(SYS_NODE_SOCKET(sys_node), (int)level, (int)optname, (const char*)vptr, vlen);
		if (rx <= -1) rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_NULL);
	}

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}
/* ------------------------------------------------------------ */

/*
 sys::openlog("remote://192.168.1.23:1234/test", sys::LOG_OPT_PID | sys::LOG_OPT_NDELAY, sys::LOG_FAC_LOCAL0);
 for (i = 0; i < 10; i++) sys::writelog(sys::LOG_PRI_DEBUG, "hello world " i);
 sys::closelog();

local://xxx opens the local syslog using the openlog() call in the libc library.
openlog() affects the entire process.

to open /dev/log on the local system for the current running context,
you can specify the remote:// with /dev/log or @/dev/log.
 sys::openlog("remote:///dev/log/xxx", sys::LOG_OPT_PID | sys::LOG_OPT_NDELAY, sys::LOG_FAC_LOCAL0);
 sys::openlog("remote://@/dev/log/xxx", sys::LOG_OPT_PID | sys::LOG_OPT_NDELAY, sys::LOG_FAC_LOCAL0);
 */
static hawk_int_t open_remote_log_socket (hawk_rtx_t* rtx, rtx_data_t* rdp)
{
	sys_socket_t sck;
	hawk_int_t rx;
	int domain = hawk_skad_get_family(&rdp->log.skad);
	int type = SOCK_DGRAM;

	HAWK_ASSERT(rdp->log.sck == SYS_INVALID_SOCKET);

#if !defined(_WIN32) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
	type |= SOCK_NONBLOCK;
	type |= SOCK_CLOEXEC;
open_socket:
#endif
	sck = socket(domain, type, 0);
	if (sck == SYS_INVALID_SOCKET)
	{
	#if !defined(_WIN32) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
		if (errno == EINVAL && (type & (SOCK_NONBLOCK | SOCK_CLOEXEC)))
		{
			type &= ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
			goto open_socket;
		}
	#endif
		return set_error_on_sys_list_with_socket_error(rtx, &rdp->sys_list, HAWK_T("unable to open log socket"));
	}
	else
	{
	#if !defined(_WIN32) && defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
		if (type & (SOCK_NONBLOCK | SOCK_CLOEXEC)) goto done;
	#endif
	}

#if defined(_WIN32)
	{
		u_long nonblock = 1;
		if (ioctlsocket(sck, FIONBIO, &nonblock) != 0) goto oops_with_socket_error;
		if (SetHandleInformation((HANDLE)sck, HANDLE_FLAG_INHERIT, 0) == FALSE)
		{
			DWORD err = GetLastError();
			if (err != ERROR_CALL_NOT_IMPLEMENTED)
			{
				rx = set_error_on_sys_list(rtx, &rdp->sys_list, hawk_syserr_to_errnum(err), HAWK_T("unable to disable log socket inheritance"));
				goto oops;
			}
		}
	}
#else
#if defined(F_GETFD)
	{
		int flags;

		flags = fcntl(sck, F_GETFD, 0);
		if (flags <= -1) goto oops_with_socket_error;
#if defined(FD_CLOEXEC)
		flags |= FD_CLOEXEC;
#endif
	#if defined(F_SETFD)
		if (fcntl(sck, F_SETFD, flags) <= -1) goto oops_with_socket_error;
	#endif
	}
#endif
#if defined(F_GETFL) && defined(F_SETFL) && defined(O_NONBLOCK)
	{
		int flags;

		flags = fcntl(sck, F_GETFL, 0);
		if (flags <= -1) goto oops_with_socket_error;
#if defined(O_NONBLOCK)
		flags |= O_NONBLOCK;
#endif
		if (fcntl(sck, F_SETFL, flags) <= -1) goto oops_with_socket_error;
	}
#endif
#endif

done:
	rdp->log.sck = sck;
	return 0;

oops_with_socket_error:
	rx = set_error_on_sys_list_with_socket_error(rtx, &rdp->sys_list, HAWK_T("unable to configure log socket"));
#if defined(_WIN32)
oops:
#endif
	close_sys_socket(sck);
	return rx;
}

/* wire-format facilities occupy bits 3..7. priorities occupy bits 0..2. */
#define SYS_LOG_MAX_FACILITY   (23 << 3)
#define SYS_LOG_PRIORITY_MASK  (7)
#define SYS_LOG_OPT_ISO8601    (1 << 16)

static hawk_int_t get_remote_log_offset (hawk_rtx_t* rtx, sys_list_t* sys_list, const time_t* t, const struct tm* local, int* offset)
{
	struct tm utc, * ptr;
	int days, year, seconds;

	/* compare local and UTC calendar fields for the same instant. this includes
	 * DST without relying on nonportable tm_gmtoff fields, strftime's %z support,
	 * or mktime() interpreting a UTC calendar as local time. The caller keeps a
	 * copy of local time because gmtime() may overwrite shared static storage. */
	errno = 0;
#if defined(HAVE_GMTIME_R)
	ptr = HAWK_GMTIME_R(t, &utc);
#else
	ptr = gmtime(t);
#endif
	if (!ptr)
	{
		return (errno != 0)?
			set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_T("unable to get UTC time")):
			set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("unable to get UTC time"));
	}
	if (ptr != &utc) utc = *ptr;

	days = local->tm_yday - utc.tm_yday;
	if (local->tm_year > utc.tm_year)
	{
		if (local->tm_year - 1 != utc.tm_year) goto invalid;
		year = utc.tm_year % 400 + 1900; /* reduce before adding to avoid overflow */
		days += 365 + (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
	}
	else if (local->tm_year < utc.tm_year)
	{
		if (utc.tm_year - 1 != local->tm_year) goto invalid;
		year = local->tm_year % 400 + 1900;
		days -= 365 + (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
	}

	seconds = days * 86400 + (local->tm_hour - utc.tm_hour) * 3600 +
		(local->tm_min - utc.tm_min) * 60 + local->tm_sec - utc.tm_sec;
	/* The timestamp uses a four-digit year and a whole-minute +/-HH:MM offset. */
	if (local->tm_year < -1900 || local->tm_year > 8099 ||
	    seconds <= -86400 || seconds >= 86400 || seconds % 60 != 0) goto invalid;
	*offset = seconds / 60;
	return 0;

invalid:
	return set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("local time cannot be represented with a four-digit year and a +/-HH:MM offset"));
}

static int fnc_openlog (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx = ERRNUM_TO_RC(HAWK_EOTHER);
	hawk_int_t opt, fac;
	hawk_ooch_t* ident = HAWK_NULL, * actual_ident;
	hawk_oow_t ident_len, actual_ident_len, pfxlen;
	hawk_bch_t* mbs_ident;
	hawk_skad_t skad;
	syslog_type_t log_type = SYSLOG_LOCAL;
	rtx_data_t* rdp = rtx_to_data(rtx, fi);
	sys_list_t* sys_list;

	if (HAWK_UNLIKELY(!rdp)) return -1;
	sys_list = &rdp->sys_list;
	ident = hawk_rtx_getvaloocstr(rtx, hawk_rtx_getarg(rtx, 0), &ident_len);
	if (!ident)
	{
	fail:
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}

	/* the target name contains a null character.
	 * make system return -1 */
	if (hawk_find_oochar_in_oochars(ident, ident_len, '\0'))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("invalid identifier of length %zu containing '\\0'"), ident_len);
		goto done;
	}

	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 1), &opt) <= -1) goto fail;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 2), &fac) <= -1) goto fail;
	if ((hawk_intmax_t)opt < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
	    (hawk_intmax_t)opt > (hawk_intmax_t)HAWK_TYPE_MAX(int) ||
	    (hawk_intmax_t)fac < (hawk_intmax_t)HAWK_TYPE_MIN(int) ||
	    (hawk_intmax_t)fac > (hawk_intmax_t)HAWK_TYPE_MAX(int))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("log option or facility out of range"));
		goto done;
	}

	if (fac < 0 || fac > SYS_LOG_MAX_FACILITY || (fac & SYS_LOG_PRIORITY_MASK))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("invalid log facility"));
		goto done;
	}

	if (hawk_comp_oocstr_limited(ident, HAWK_T("remote://"), (pfxlen = 9), 0) == 0 ||
	    hawk_comp_oocstr_limited(ident, HAWK_T("sock://"), (pfxlen = 7), 0) == 0)
	{
		hawk_ooch_t* slash;
		/* "remote://<target-address>/syslog-identifier"
		 * "sock://<target-address>/syslog-identifier"
		 */

		log_type = SYSLOG_REMOTE;
		actual_ident = ident + pfxlen;
		actual_ident_len = ident_len - pfxlen;
		slash = hawk_rfind_oochar_in_oochars(actual_ident, actual_ident_len, '/'); // find the last slash
		if (!slash)
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("invalid identifier '%js' with remote address"), ident);
			goto done;
		}
		if (hawk_gem_oocharstoskad(hawk_rtx_getgem(rtx), actual_ident, slash - actual_ident, &skad) <= -1)
		{
			rx = copy_error_to_sys_list(rtx, sys_list);
			goto done;
		}
		actual_ident = slash + 1;
	}
	else if (hawk_comp_oocstr_limited(ident, HAWK_T("local://"), (pfxlen = 8), 0) == 0)
	{
		/* local://syslog-identifier */
		actual_ident = ident + pfxlen;
	}
	else
	{
		actual_ident = ident;
	}

#if !defined(ENABLE_SYSLOG)
	if (log_type == SYSLOG_LOCAL)
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_T("local syslog is not supported"));
		goto done;
	}
#endif

#if defined(HAWK_OOCH_IS_BCH)
	mbs_ident = hawk_rtx_dupbcstr(rtx, actual_ident, HAWK_NULL);
#else
	mbs_ident = hawk_rtx_duputobcstr(rtx, actual_ident, HAWK_NULL);
#endif
	if (!mbs_ident)
	{
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}

	if (rdp->log.sck != SYS_INVALID_SOCKET)
	{
		int n;

		n = close_sys_socket(rdp->log.sck);
		/* invalidate it here regardless of success or failure. */
		rdp->log.sck = SYS_INVALID_SOCKET;

		if (n <= -1)
		{
			/* capture the native error before allocator cleanup. */
			rx = set_error_on_sys_list_with_socket_error(
				rtx, sys_list, HAWK_T("unable to close previous log socket"));
			hawk_rtx_freemem(rtx, mbs_ident);
			goto done;
		}
	}

#if defined(ENABLE_SYSLOG)
	if (rdp->log.syslog_opened)
	{
		closelog();
		rdp->log.syslog_opened = 0;
	}
#endif

	if (rdp->log.ident) hawk_rtx_freemem(rtx, rdp->log.ident);
	rdp->log.ident = mbs_ident;

	rdp->log.type = log_type;
	rdp->log.opt = (int)opt;
	rdp->log.fac = (int)fac;
	if (rdp->log.type == SYSLOG_LOCAL)
	{
	#if defined(ENABLE_SYSLOG)
		/* hawk-specific timestamp options do not belong to native openlog(). */
		openlog(mbs_ident, (int)opt & ~SYS_LOG_OPT_ISO8601, (int)fac);
		rdp->log.syslog_opened = 1;
	#endif
	}
	else if (rdp->log.type == SYSLOG_REMOTE)
	{
		rdp->log.skad = skad;
	#if defined(LOG_NDELAY)
		if ((opt & LOG_NDELAY) && rdp->log.sck == SYS_INVALID_SOCKET)
		{
			rx = open_remote_log_socket(rtx, rdp);
			if (rx < 0) goto done;
		}
	#endif
	}

	rx = ERRNUM_TO_RC(HAWK_ENOERR);

done:
	if (ident) hawk_rtx_freevaloocstr(rtx, hawk_rtx_getarg(rtx, 0), ident);

	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_closelog (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx = ERRNUM_TO_RC(HAWK_ENOERR);
	rtx_data_t* rdp = rtx_to_data(rtx, fi);

	if (HAWK_UNLIKELY(!rdp)) return -1;
	switch (rdp->log.type)
	{
		case SYSLOG_LOCAL:
		#if defined(ENABLE_SYSLOG)
			closelog();
			/* closelog() might be called without openlog(). so there is no
			 * check if syslog_opened is true.
			 * it is just used as an indicator to decide wheter closelog()
			 * should be called upon module finalization(fini). */
			rdp->log.syslog_opened = 0;
		#endif
			break;

		case SYSLOG_REMOTE:
			if (rdp->log.sck != SYS_INVALID_SOCKET)
			{
				/* Capture the socket error before cleanup can overwrite it.
				 * Discard the state even on failure; retrying close may affect
				 * a descriptor that has already been released and reused. */
				if (close_sys_socket(rdp->log.sck) <= -1)
					rx = set_error_on_sys_list_with_socket_error(rtx, &rdp->sys_list, HAWK_T("unable to close log socket"));
				rdp->log.sck = SYS_INVALID_SOCKET;
			}

			if (rdp->log.dmsgbuf)
			{
				hawk_becs_close(rdp->log.dmsgbuf);
				rdp->log.dmsgbuf = HAWK_NULL;
			}

			break;
	}

	if (rdp->log.ident)
	{
		hawk_rtx_freemem(rtx, rdp->log.ident);
		rdp->log.ident = HAWK_NULL;
	}

	/* back to the local syslog in case writelog() is called
	 * without another openlog() after this closelog() */
	rdp->log.type = SYSLOG_LOCAL;

	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

static int fnc_writelog (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_int_t rx = ERRNUM_TO_RC(HAWK_EOTHER);
	hawk_int_t pri;
	hawk_ooch_t* msg = HAWK_NULL;
	hawk_oow_t msglen;
	rtx_data_t* rdp = rtx_to_data(rtx, fi);
	sys_list_t* sys_list;

	if (HAWK_UNLIKELY(!rdp)) return -1;
	sys_list = &rdp->sys_list;
	if (hawk_rtx_valtoint_inline(rtx, hawk_rtx_getarg(rtx, 0), &pri) <= -1)
	{
	fail:
		rx = copy_error_to_sys_list(rtx, sys_list);
		goto done;
	}
	if (pri < 0 || pri > (SYS_LOG_MAX_FACILITY | SYS_LOG_PRIORITY_MASK))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("log priority out of range"));
		goto done;
	}

	msg = hawk_rtx_getvaloocstr(rtx, hawk_rtx_getarg(rtx, 1), &msglen);
	if (!msg) goto fail;

	if (hawk_find_oochar_in_oochars(msg, msglen, '\0'))
	{
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_NULL);
		goto done;
	}

	if (rdp->log.type == SYSLOG_LOCAL)
	{
	#if defined(ENABLE_SYSLOG)
		#if defined(HAWK_OOCH_IS_BCH)
		syslog((int)pri, "%s", msg);
		#else
		{
			hawk_bch_t* mbs;
			mbs = hawk_rtx_duputobcstr(rtx, msg, HAWK_NULL);
			if (!mbs) goto fail;
			syslog((int)pri, "%s", mbs);
			hawk_rtx_freemem(rtx, mbs);
		}
		#endif
	#else
		rx = set_error_on_sys_list(rtx, sys_list, HAWK_ENOSUP, HAWK_T("local syslog is not supported"));
		goto done;
	#endif
	}
	else if (rdp->log.type == SYSLOG_REMOTE)
	{
		static const hawk_bch_t* __syslog_month_names[] =
		{
			"Jan", "Feb", "Mar", "Apr", "May", "Jun",
			"Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
		};

		hawk_ntime_t now;
		struct tm tm, * tmx;
		time_t t;

		if (rdp->log.sck == SYS_INVALID_SOCKET)
		{
			rx = open_remote_log_socket(rtx, rdp);
			if (rx < 0) goto done;
		}

		if (!rdp->log.dmsgbuf)
		{
			rdp->log.dmsgbuf = hawk_becs_open(hawk_rtx_getgem(rtx), 0, 0);
			if (!rdp->log.dmsgbuf) goto fail;
		}

		if (hawk_get_ntime(&now) <= -1)
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_ESYSERR, HAWK_T("unable to get time"));
			goto done;
		}

		t = now.sec;
		errno = 0;
	#if defined(HAVE_LOCALTIME_R)
		tmx = HAWK_LOCALTIME_R(&t, &tm);
	#else
		tmx = localtime(&t);
	#endif
		if (!tmx)
		{
			rx = (errno != 0)?
				set_error_on_sys_list_with_errno(rtx, sys_list, HAWK_T("unable to get local time")):
				set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("unable to get local time"));
			goto done;
		}
		if (tmx != &tm) tm = *tmx;
		tmx = &tm;

		if (rdp->log.opt & SYS_LOG_OPT_ISO8601)
		{
			int offset, magnitude;

			rx = get_remote_log_offset(rtx, sys_list, &t, tmx, &offset);
			if (rx < 0) goto done;
			magnitude = (offset < 0)? -offset: offset;
			if (hawk_becs_fmt(
				rdp->log.dmsgbuf, HAWK_BT("<%d>%04d-%02d-%02dT%02d:%02d:%02d%c%02d:%02d "),
				(int)((pri & ~SYS_LOG_PRIORITY_MASK)? pri: (rdp->log.fac | pri)),
				tmx->tm_year + 1900, tmx->tm_mon + 1, tmx->tm_mday,
				tmx->tm_hour, tmx->tm_min, tmx->tm_sec,
				(offset < 0)? '-': '+', magnitude / 60, magnitude % 60) == (hawk_oow_t)-1) goto fail;
		}
		else
		{
			if (hawk_becs_fmt(
				rdp->log.dmsgbuf, HAWK_BT("<%d>%hs %02d %02d:%02d:%02d "),
				(int)((pri & ~SYS_LOG_PRIORITY_MASK)? pri: (rdp->log.fac | pri)),
				__syslog_month_names[tmx->tm_mon], tmx->tm_mday,
				tmx->tm_hour, tmx->tm_min, tmx->tm_sec) == (hawk_oow_t)-1) goto fail;
		}

		if (rdp->log.ident || (rdp->log.opt & LOG_PID))
		{
			/* if the identifier is set or LOG_PID is set, the produced tag won't be empty.
				* so appending ':' is kind of ok */
			if (hawk_becs_fcat(rdp->log.dmsgbuf, HAWK_BT("%hs"), (rdp->log.ident? rdp->log.ident: HAWK_BT(""))) == (hawk_oow_t)-1) goto fail;
			if (rdp->log.opt & LOG_PID)
			{
			#if defined(_WIN32)
				if (hawk_becs_fcat(rdp->log.dmsgbuf, HAWK_BT("[%lu]"), (unsigned long)GetCurrentProcessId()) == (hawk_oow_t)-1) goto fail;
			#else
				if (hawk_becs_fcat(rdp->log.dmsgbuf, HAWK_BT("[%d]"), (int)HAWK_GETPID()) == (hawk_oow_t)-1) goto fail;
			#endif
			}
			if (hawk_becs_fcat(rdp->log.dmsgbuf, HAWK_BT(": ")) == (hawk_oow_t)-1) goto fail;
		}

	#if defined(HAWK_OOCH_IS_BCH)
		if (hawk_becs_fcat(rdp->log.dmsgbuf, HAWK_BT("%hs"), msg) == (hawk_oow_t)-1) goto fail;
	#else
		if (hawk_becs_fcat(rdp->log.dmsgbuf, HAWK_BT("%ls"), msg) == (hawk_oow_t)-1) goto fail;
	#endif

	#if defined(_WIN32)
		if (HAWK_BECS_LEN(rdp->log.dmsgbuf) > HAWK_TYPE_MAX(int))
		{
			rx = set_error_on_sys_list(rtx, sys_list, HAWK_EINVAL, HAWK_T("log datagram too large"));
			goto done;
		}
	#endif
		if (sendto(rdp->log.sck, HAWK_BECS_PTR(rdp->log.dmsgbuf), HAWK_BECS_LEN(rdp->log.dmsgbuf),
		           0, (struct sockaddr*)&rdp->log.skad, hawk_skad_get_size(&rdp->log.skad)) <= -1)
		{
			rx = set_error_on_sys_list_with_socket_error(rtx, sys_list, HAWK_T("unable to write to log socket"));
			goto done;
		}
	}

	rx = ERRNUM_TO_RC(HAWK_ENOERR);

done:
	if (msg) hawk_rtx_freevaloocstr(rtx, hawk_rtx_getarg(rtx, 1), msg);

	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/* ------------------------------------------------------------ */

#define ENDIAN_BIG    1
#define ENDIAN_LITTLE 2
#if defined(HAWK_ENDIAN_BIG)
#	define ENDIAN_NATIVE ENDIAN_BIG
#else
#	define ENDIAN_NATIVE ENDIAN_LITTLE
#endif

#if 0
struct st_uint16_t { hawk_uint8_t x; hawk_uint16_t y; };
struct st_uint32_t { hawk_uint8_t x; hawk_uint32_t y; };
struct st_uint64_t { hawk_uint8_t x; hawk_uint64_t y; };
struct st_intptr_t { hawk_uint8_t x; hawk_uintptr_t y; };
struct st_float_t { hawk_uint8_t x; float y; };
struct st_double_t { hawk_uint8_t x; double y; };
struct st_pointer_t { hawk_uint8_t x; void* y; };

#define AL_UINT16 (HAWK_SIZEOF(struct st_uint16_t) - HAWK_SIZEOF(hawk_uint16_t))
#define AL_UINT32 (HAWK_SIZEOF(struct st_uint32_t) - HAWK_SIZEOF(hawk_uint32_t))
#define AL_UINT64 (HAWK_SIZEOF(struct st_uint64_t) - HAWK_SIZEOF(hawk_uint64_t))
#define AL_UINTPTR (HAWK_SIZEOF(struct st_uintptr_t) - HAWK_SIZEOF(hawk_uintptr_t))
#define AL_FLOAT (HAWK_SIZEOF(struct st_float_t) - HAWK_SIZEOF(float))
#define AL_DOUBLE (HAWK_SIZEOF(struct st_double_t) - HAWK_SIZEOF(double))
#define AL_POINTER (HAWK_SIZEOF(struct st_pointer_t) - HAWK_SIZEOF(void*))
#endif

/*
Byte-Order
=	native
<	little-endian
>	big-endian
!	network (= big-endian)

b	hawk_int8_t
B	hawk_uint8_t
h	hawk_int16_t
H	hawk_uint16_t
i	hawk_int32_t
I	hawk_uint32_t
l	hawk_int64_t
L	hawk_uint64_t
q	hawk_intmax_t
Q	hawk_uintmax_t
n	hawk_intptr_t
N	hawk_uintptr_t
f	hawk_flt_t (32 bits)
d	hawk_flt_t (64 bits)
s	char[]
p	char[]
x	pad bytes
*/

static hawk_oow_t pack_uint16 (hawk_uint8_t* dst, hawk_uint16_t val, int endian)
{
	if (endian == ENDIAN_LITTLE)
	{
		*dst++ = val;
		*dst++ = val >> 8;
	}
	else
	{
		*dst++ = val >> 8;
		*dst++ = val;
	}

	return 2;
}

static hawk_oow_t pack_uint32 (hawk_uint8_t* dst, hawk_uint32_t val, int endian)
{
	if (endian == ENDIAN_LITTLE)
	{
		*dst++ = val;
		*dst++ = val >> 8;
		*dst++ = val >> 16;
		*dst++ = val >> 24;
	}
	else
	{
		*dst++ = val >> 24;
		*dst++ = val >> 16;
		*dst++ = val >> 8;
		*dst++ = val;
	}

	return 4;
}

#if defined(HAWK_SIZEOF_UINT64_T) && (HAWK_SIZEOF_UINT64_T > 0)
static hawk_oow_t pack_uint64 (hawk_uint8_t* dst, hawk_uint64_t val, int endian)
{
	if (endian == ENDIAN_LITTLE)
	{
		*dst++ = val;
		*dst++ = val >> 8;
		*dst++ = val >> 16;
		*dst++ = val >> 24;
		*dst++ = val >> 32;
		*dst++ = val >> 40;
		*dst++ = val >> 48;
		*dst++ = val >> 56;
	}
	else
	{
		*dst++ = val >> 56;
		*dst++ = val >> 48;
		*dst++ = val >> 40;
		*dst++ = val >> 32;
		*dst++ = val >> 24;
		*dst++ = val >> 16;
		*dst++ = val >> 8;
		*dst++ = val;
	}

	return 8;
}
#endif

static hawk_oow_t pack_uintmax_t (hawk_uint8_t* dst, hawk_uintmax_t val, int endian)
{
	hawk_uintmax_t i;

	if (endian == ENDIAN_LITTLE)
	{
		for (i = 0; i < HAWK_SIZEOF(hawk_uintmax_t); i++) *dst++ = val >> (i * 8);
	}
	else
	{
		for (i = HAWK_SIZEOF(hawk_uintmax_t); i > 0; ) *dst++ = val >> ((--i) * 8);
	}
	return HAWK_SIZEOF(hawk_uintmax_t);
}

static hawk_oow_t pack_uintptr_t (hawk_uint8_t* dst, hawk_uintptr_t val, int endian)
{
	hawk_uintptr_t i;

	if (endian == ENDIAN_LITTLE)
	{
		for (i = 0; i < HAWK_SIZEOF(hawk_uintptr_t); i++) *dst++ = val >> (i * 8);
	}
	else
	{
		for (i = HAWK_SIZEOF(hawk_uintptr_t); i > 0; ) *dst++ = val >> ((--i) * 8);
	}
	return HAWK_SIZEOF(hawk_uintptr_t);
}

static int ensure_pack_buf (hawk_rtx_t* rtx, rtx_data_t* rdp, hawk_oow_t reqsz)
{
	if (reqsz > rdp->pack.capa - rdp->pack.len)
	{
		hawk_uint8_t* tmp;
		hawk_oow_t newcapa;

		if (rdp->pack.len > (HAWK_TYPE_MAX(hawk_oow_t) >> 1) - 255 ||
		    reqsz > (HAWK_TYPE_MAX(hawk_oow_t) >> 1) - 255 - rdp->pack.len)
		{
			hawk_rtx_seterrnum(rtx, HAWK_NULL, HAWK_EINVAL);
			return -1;
		}
		newcapa = HAWK_ALIGN_POW2(rdp->pack.len + reqsz, 256);
		if (rdp->pack.ptr == rdp->pack.__static_buf)
		{
			tmp = hawk_rtx_allocmem(rtx, newcapa);
			if (HAWK_UNLIKELY(!tmp)) return -1;
			HAWK_MEMCPY(tmp, rdp->pack.__static_buf, rdp->pack.len);
		}
		else
		{
			tmp = hawk_rtx_reallocmem(rtx, rdp->pack.ptr, newcapa);
			if (HAWK_UNLIKELY(!tmp)) return -1;
		}

		rdp->pack.ptr = tmp;
		rdp->pack.capa = newcapa;
	}

	return 0;
}

static hawk_int_t pack_data (hawk_rtx_t* rtx, const hawk_oocs_t* fmt, const hawk_fnc_info_t* fi, rtx_data_t* rdp)
{
	hawk_oow_t rep_cnt, rep_set, rc;
	const hawk_ooch_t* fmtp, *fmte;
	hawk_oow_t arg_idx, arg_cnt;
	int endian = ENDIAN_NATIVE;

#define PACK_CHECK_ARG_AND_BUF(reqarg, reqsz) do { \
	if (arg_cnt - arg_idx < reqarg) return set_error_on_sys_list(rtx, &rdp->sys_list, HAWK_EARGTF, HAWK_NULL); \
	if (rep_cnt > HAWK_TYPE_MAX(hawk_oow_t) / (reqsz)) return set_error_on_sys_list(rtx, &rdp->sys_list, HAWK_EINVAL, HAWK_T("repeat count too large")); \
	if (ensure_pack_buf(rtx, rdp, rep_cnt * (reqsz)) <= -1) goto oops_internal; \
} while(0)

	rdp->pack.len = 0;

	arg_idx = 2; /* set past the format specifier */
	arg_cnt = hawk_rtx_getnargs(rtx);

	rep_cnt = 1;
	rep_set = 0;

	fmte = fmt->ptr + fmt->len;
	for (fmtp = fmt->ptr; fmtp < fmte; fmtp++)
	{
		switch (*fmtp)
		{
		#if 0
			case '@': /* native size, native alignment */
				break;
		#endif

			case '=': /* native endian, no alignment */
				endian = ENDIAN_NATIVE;
				break;

			case '<': /* little-endian, no alignment */
				endian = ENDIAN_LITTLE;
				break;

			case '>': /* big-endian, no alignment */
			case '!': /* network, no alignment */
				endian = ENDIAN_BIG;
				break;

			case 'x': /* zero-padding */
				PACK_CHECK_ARG_AND_BUF(0, HAWK_SIZEOF(hawk_uint8_t));
				for (rc = 0; rc < rep_cnt; rc++) rdp->pack.ptr[rdp->pack.len++] = 0;
				break;

			case 'b': /* byte, char */
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_int8_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.ptr[rdp->pack.len++] = (hawk_int8_t)v;
				}
				break;
			}

			case 'B':
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_uint8_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.ptr[rdp->pack.len++] = (hawk_uint8_t)v;
				}
				break;
			}

			case 'h': /* 2 bytes signed */
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_int16_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.len += pack_uint16(&rdp->pack.ptr[rdp->pack.len], (hawk_int16_t)v, endian);
				}
				break;
			}

			case 'H': /* 2 bytes unsigned */
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_uint16_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.len += pack_uint16(&rdp->pack.ptr[rdp->pack.len], (hawk_uint16_t)v, endian);
				}
				break;
			}

			case 'i':
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_int32_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.len += pack_uint32(&rdp->pack.ptr[rdp->pack.len], (hawk_int32_t)v, endian);
				}
				break;
			}

			case 'I':
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_uint32_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.len += pack_uint32(&rdp->pack.ptr[rdp->pack.len], (hawk_uint32_t)v, endian);
				}
				break;
			}

		#if defined(HAWK_SIZEOF_INT64_T) && (HAWK_SIZEOF_INT64_T > 0)
			case 'l':
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_int64_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.len += pack_uint64(&rdp->pack.ptr[rdp->pack.len], (hawk_int64_t)v, endian);
				}
				break;
			}
		#endif

		#if defined(HAWK_SIZEOF_UINT64_T) && (HAWK_SIZEOF_UINT64_T > 0)
			case 'L':
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_uint64_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.len += pack_uint64(&rdp->pack.ptr[rdp->pack.len], (hawk_uint64_t)v, endian);
				}
				break;
			}
		#endif

			case 'q':
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_intmax_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.len += pack_uintmax_t(&rdp->pack.ptr[rdp->pack.len], (hawk_intmax_t)v, endian);
				}
				break;
			}

			case 'Q':
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_uintmax_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.len += pack_uintmax_t(&rdp->pack.ptr[rdp->pack.len], (hawk_uintmax_t)v, endian);
				}
				break;
			}

			case 'n':
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_intptr_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.len += pack_uintptr_t(&rdp->pack.ptr[rdp->pack.len], (hawk_intptr_t)v, endian);
				}
				break;
			}

			case 'N':
			{
				hawk_int_t v;
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_uintptr_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoint_inline(rtx, tmp, &v) <= -1) goto oops_internal;
					rdp->pack.len += pack_uintptr_t(&rdp->pack.ptr[rdp->pack.len], (hawk_uintptr_t)v, endian);
				}
				break;
			}

			case 'f':
			{

				hawk_flt_t v;
				float x;
				hawk_uint32_t y;
				HAWK_ASSERT(HAWK_SIZEOF(float) == HAWK_SIZEOF(hawk_uint32_t));
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_uint32_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoflt(rtx, tmp, &v) <= -1) goto oops_internal;
					x = (float)v;
					HAWK_MEMCPY(&y, &x, HAWK_SIZEOF(y));
					rdp->pack.len += pack_uint32(&rdp->pack.ptr[rdp->pack.len], y, endian);
				}
				break;
			}

		#if defined(HAWK_SIZEOF_UINT64_T) && (HAWK_SIZEOF_UINT64_T > 0)
			case 'd':
			{
				hawk_flt_t v;
				double x;
				hawk_uint64_t y;
				HAWK_ASSERT(HAWK_SIZEOF(double) == HAWK_SIZEOF(hawk_uint64_t));
				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_uint64_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_val_t* tmp = hawk_rtx_getarg(rtx, arg_idx++);
					if (hawk_rtx_valtoflt(rtx, tmp, &v) <= -1) goto oops_internal;
					x = (double)v;
					HAWK_MEMCPY(&y, &x, HAWK_SIZEOF(y));
					rdp->pack.len += pack_uint64(&rdp->pack.ptr[rdp->pack.len], y, endian);
				}
				break;
			}
		#endif

			case 'c':
			{
				hawk_val_t* a;
				hawk_bcs_t tmp;

				PACK_CHECK_ARG_AND_BUF(rep_cnt, HAWK_SIZEOF(hawk_uint8_t));

				for (rc = 0; rc < rep_cnt; rc++)
				{
					a = hawk_rtx_getarg(rtx, arg_idx++);

					tmp.ptr = hawk_rtx_getvalbcstr(rtx, a, &tmp.len);
					if (HAWK_UNLIKELY(!tmp.ptr)) goto oops_internal;

					if (tmp.len < 1)
					{
						hawk_rtx_freevalbcstr(rtx, a, tmp.ptr);
						return set_error_on_sys_list(rtx, &rdp->sys_list, HAWK_EINVAL, HAWK_T("data too short for '%jc'"), *fmtp);
					}
					rdp->pack.ptr[rdp->pack.len++] = tmp.ptr[0];
					hawk_rtx_freevalbcstr(rtx, a, tmp.ptr);
				}
				break;
			}


			case 's':
			case 'p':
			{
				hawk_val_t* a;
				hawk_bcs_t tmp;

				PACK_CHECK_ARG_AND_BUF(1, HAWK_SIZEOF(hawk_uint8_t));

				a = hawk_rtx_getarg(rtx, arg_idx++);

				tmp.ptr = hawk_rtx_getvalbcstr(rtx, a, &tmp.len);
				if (HAWK_UNLIKELY(!tmp.ptr)) goto oops_internal;

				if (rep_cnt > tmp.len)
				{
					hawk_rtx_freevalbcstr(rtx, a, tmp.ptr);
					return set_error_on_sys_list(rtx, &rdp->sys_list, HAWK_EINVAL, HAWK_T("data too short for '%jc'"), *fmtp);
				}

				for (rc = 0; rc < rep_cnt; rc++)
				{
					rdp->pack.ptr[rdp->pack.len++] = (hawk_uint8_t)tmp.ptr[rc];
				}
				hawk_rtx_freevalbcstr(rtx, a, tmp.ptr);
				break;
			}

			default:
				if (hawk_is_ooch_digit(*fmtp))
				{
					if (!rep_set)
					{
						rep_cnt = 0;
						rep_set = 1;
					}
					if (rep_cnt > (HAWK_TYPE_MAX(hawk_oow_t) - (*fmtp - '0')) / 10)
						return set_error_on_sys_list(rtx, &rdp->sys_list, HAWK_EINVAL, HAWK_T("repeat count too large"));
					rep_cnt = rep_cnt * 10 + (*fmtp - '0');
				}
				else if (!hawk_is_ooch_space(*fmtp))
				{
					return set_error_on_sys_list(rtx, &rdp->sys_list, HAWK_EINVAL, HAWK_T("invalid specifier - %jc"), *fmtp);
				}
				break;
		}

		if (!hawk_is_ooch_digit(*fmtp) && !hawk_is_ooch_space(*fmtp))
		{
			rep_cnt = 1;
			rep_set = 0;
		}
	}

	return 0;

oops_internal:
	return copy_error_to_sys_list(rtx, &rdp->sys_list);
}

static hawk_uint16_t unpack_uint16 (const hawk_uint8_t* binp, int endian)
{
	hawk_uint16_t v;

	if (endian == ENDIAN_LITTLE)
	{
		v = *binp++;
		v |= (hawk_uint16_t)(*binp++) << 8;
	}
	else
	{
		v = (hawk_uint16_t)(*binp++) << 8;
		v |= *binp++;
	}
	return v;
}

static hawk_int16_t unpack_int16 (const hawk_uint8_t* binp, int endian)
{
	hawk_uint16_t v = unpack_uint16(binp, endian);
	return (v <= HAWK_TYPE_MAX(hawk_int16_t))? (hawk_int16_t)v: ((hawk_int16_t)-1 - (hawk_int16_t)(HAWK_TYPE_MAX(hawk_uint16_t) - v));
}

static hawk_uint32_t unpack_uint32 (const hawk_uint8_t* binp, int endian)
{
	hawk_uint32_t v;

	if (endian == ENDIAN_LITTLE)
	{
		v = *binp++;
		v |= (hawk_uint32_t)(*binp++) << 8;
		v |= (hawk_uint32_t)(*binp++) << 16;
		v |= (hawk_uint32_t)(*binp++) << 24;
	}
	else
	{
		v = (hawk_uint32_t)(*binp++) << 24;
		v |= (hawk_uint32_t)(*binp++) << 16;
		v |= (hawk_uint32_t)(*binp++) << 8;
		v |= *binp++;
	}
	return v;
}

static hawk_int32_t unpack_int32 (const hawk_uint8_t* binp, int endian)
{
	hawk_uint32_t v = unpack_uint32 (binp, endian);
	return (v <= HAWK_TYPE_MAX(hawk_int32_t))? (hawk_int32_t)v: ((hawk_int32_t)-1 - (hawk_int32_t)(HAWK_TYPE_MAX(hawk_uint32_t) - v));
}

#if defined(HAWK_SIZEOF_UINT64_T) && (HAWK_SIZEOF_UINT64_T > 0)
static hawk_uint64_t unpack_uint64 (const hawk_uint8_t* binp, int endian)
{
	hawk_uint64_t v;

	if (endian == ENDIAN_LITTLE)
	{
		v = *binp++;
		v |= (hawk_uint64_t)(*binp++) << 8;
		v |= (hawk_uint64_t)(*binp++) << 16;
		v |= (hawk_uint64_t)(*binp++) << 24;
		v |= (hawk_uint64_t)(*binp++) << 32;
		v |= (hawk_uint64_t)(*binp++) << 40;
		v |= (hawk_uint64_t)(*binp++) << 48;
		v |= (hawk_uint64_t)(*binp++) << 56;
	}
	else
	{
		v = (hawk_uint64_t)(*binp++) << 56;
		v |= (hawk_uint64_t)(*binp++) << 48;
		v |= (hawk_uint64_t)(*binp++) << 40;
		v |= (hawk_uint64_t)(*binp++) << 32;
		v |= (hawk_uint64_t)(*binp++) << 24;
		v |= (hawk_uint64_t)(*binp++) << 16;
		v |= (hawk_uint64_t)(*binp++) << 8;
		v |= *binp++;
	}
	return v;
}
#endif

#if defined(HAWK_SIZEOF_INT64_T) && (HAWK_SIZEOF_INT64_T > 0)
static hawk_int64_t unpack_int64 (const hawk_uint8_t* binp, int endian)
{
	hawk_uint64_t v = unpack_uint64(binp, endian);
	return (v <= HAWK_TYPE_MAX(hawk_int64_t))? (hawk_int64_t)v: ((hawk_int64_t)-1 - (hawk_int64_t)(HAWK_TYPE_MAX(hawk_uint64_t) - v));
}
#endif

static hawk_uintmax_t unpack_uintmax (const hawk_uint8_t* binp, int endian)
{
	hawk_uintmax_t v = 0;
	hawk_oow_t i;

	if (endian == ENDIAN_LITTLE)
	{
		for (i = 0; i < HAWK_SIZEOF(hawk_uintmax_t); i++) v |= (hawk_uintmax_t)(*binp++) << (i * 8);
	}
	else
	{
		for (i = HAWK_SIZEOF(hawk_uintmax_t); i > 0; ) v |= (hawk_uintmax_t)(*binp++) << ((--i) * 8);
	}
	return v;
}

static hawk_intmax_t unpack_intmax (const hawk_uint8_t* binp, int endian)
{
	hawk_uintmax_t v = unpack_uintmax(binp, endian);
	return (v <= HAWK_TYPE_MAX(hawk_intmax_t))? (hawk_intmax_t)v: ((hawk_intmax_t)-1 - (hawk_intmax_t)(HAWK_TYPE_MAX(hawk_uintmax_t) - v));
}

static hawk_uintptr_t unpack_uintptr (const hawk_uint8_t* binp, int endian)
{
	hawk_uintptr_t v = 0;
	hawk_oow_t i;

	if (endian == ENDIAN_LITTLE)
	{
		for (i = 0; i < HAWK_SIZEOF(hawk_uintptr_t); i++) v |= (hawk_uintptr_t)(*binp++) << (i * 8);
	}
	else
	{
		for (i = HAWK_SIZEOF(hawk_uintptr_t); i > 0; ) v |= (hawk_uintptr_t)(*binp++) << ((--i) * 8);
	}
	return v;
}

static hawk_intptr_t unpack_intptr (const hawk_uint8_t* binp, int endian)
{
	hawk_uintptr_t v = unpack_uintptr(binp, endian);
	return (v <= HAWK_TYPE_MAX(hawk_intptr_t))? (hawk_intptr_t)v: ((hawk_intptr_t)-1 - (hawk_intptr_t)(HAWK_TYPE_MAX(hawk_uintptr_t) - v));
}

static hawk_val_t* make_unpacked_intval (hawk_rtx_t* rtx, hawk_intmax_t value)
{
	hawk_intmax_t maxint = (hawk_intmax_t)(HAWK_TYPE_MAX(hawk_uint_t) >> 1);

	if (value < -maxint - 1 || value > maxint)
	{
		hawk_rtx_seterrbfmt(rtx, HAWK_NULL, HAWK_EINVAL, "unpacked integer out of range");
		return HAWK_NULL;
	}
	return hawk_rtx_makeintval_inline(rtx, (hawk_int_t)value);
}

static hawk_val_t* make_unpacked_uintval (hawk_rtx_t* rtx, hawk_uintmax_t value)
{
	if (value > (hawk_uintmax_t)(HAWK_TYPE_MAX(hawk_uint_t) >> 1))
	{
		hawk_rtx_seterrbfmt(rtx, HAWK_NULL, HAWK_EINVAL, "unpacked unsigned integer out of range");
		return HAWK_NULL;
	}
	return hawk_rtx_makeintval_inline(rtx, (hawk_int_t)value);
}

static hawk_int_t unpack_data (hawk_rtx_t* rtx, const hawk_bcs_t* bin, const hawk_oocs_t* fmt, const hawk_fnc_info_t* fi, rtx_data_t* rdp)
{
	const hawk_ooch_t* fmtp, * fmte;
	const hawk_uint8_t* binp, * bine;
	hawk_oow_t rep_cnt, rep_set, rc;
	hawk_oow_t arg_idx, arg_cnt;
	int endian = ENDIAN_NATIVE;
	int n;
	hawk_val_t* v;

#define UNPACK_CHECK_ARG_AND_DATA(reqarg, reqsz) do { \
	if (arg_cnt - arg_idx < reqarg) return set_error_on_sys_list(rtx, &rdp->sys_list, HAWK_EARGTF, HAWK_NULL); \
	if (rep_cnt > (hawk_oow_t)(bine - binp) / (reqsz)) return set_error_on_sys_list(rtx, &rdp->sys_list, HAWK_EINVAL, HAWK_T("insufficient binary data")); \
} while(0)

	arg_idx = 2; /* set past the format specifier */
	arg_cnt = hawk_rtx_getnargs(rtx);

	rep_cnt = 1;
	rep_set = 0;

	binp = (hawk_uint8_t*)bin->ptr;
	bine = (hawk_uint8_t*)bin->ptr + bin->len;
	fmte = fmt->ptr + fmt->len;
	for (fmtp = fmt->ptr; fmtp < fmte; fmtp++)
	{
		switch (*fmtp)
		{
			case '=': /* native */
				endian = ENDIAN_NATIVE;
				break;

			case '<': /* little-endian */
				endian = ENDIAN_LITTLE;
				break;

			case '>': /* big-endian */
			case '!': /* network */
				endian = ENDIAN_BIG;
				break;

			case 'x':
				UNPACK_CHECK_ARG_AND_DATA(0, 1);
				binp += rep_cnt;
				break;

			case 'b':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_int8_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_int8_t tmp = (hawk_int8_t)*binp++;
					v = make_unpacked_intval(rtx, tmp);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

			case 'B':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_int8_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_uint8_t tmp = *binp++;
					v = make_unpacked_uintval(rtx, tmp);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

			case 'h':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_int16_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_int16_t tmp = unpack_int16(binp, endian);
					v = make_unpacked_intval(rtx, tmp);
					binp += HAWK_SIZEOF(hawk_int16_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

			case 'H':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_uint16_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_uint16_t tmp = unpack_uint16(binp, endian);
					v = make_unpacked_uintval(rtx, tmp);
					binp += HAWK_SIZEOF(hawk_uint16_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

			case 'i':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_int32_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_int32_t tmp = unpack_int32(binp, endian);
					v = make_unpacked_intval(rtx, tmp);
					binp += HAWK_SIZEOF(hawk_int32_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

			case 'I':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_uint32_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_uint32_t tmp = unpack_uint32(binp, endian);
					v = make_unpacked_uintval(rtx, tmp);
					binp += HAWK_SIZEOF(hawk_uint32_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

		#if defined(HAWK_SIZEOF_INT64_T) && (HAWK_SIZEOF_INT64_T > 0)
			case 'l':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_int64_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_int64_t tmp = unpack_int64(binp, endian);
					v = make_unpacked_intval(rtx, tmp);
					binp += HAWK_SIZEOF(hawk_int64_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}
		#endif

		#if defined(HAWK_SIZEOF_UINT64_T) && (HAWK_SIZEOF_UINT64_T > 0)
			case 'L':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_uint64_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_uint64_t tmp = unpack_uint64(binp, endian);
					v = make_unpacked_uintval(rtx, tmp);
					binp += HAWK_SIZEOF(hawk_uint64_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}
		#endif

			case 'q':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_intmax_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_intmax_t tmp = unpack_intmax(binp, endian);
					v = make_unpacked_intval(rtx, tmp);
					binp += HAWK_SIZEOF(hawk_intmax_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

			case 'Q':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_uintmax_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_uintmax_t tmp = unpack_uintmax(binp, endian);
					v = make_unpacked_uintval(rtx, tmp);
					binp += HAWK_SIZEOF(hawk_uintmax_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

			case 'n':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_intptr_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_intptr_t tmp = unpack_intptr(binp, endian);
					v = make_unpacked_intval(rtx, tmp);
					binp += HAWK_SIZEOF(hawk_intptr_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

			case 'N':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_uintptr_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					hawk_uintptr_t tmp = unpack_uintptr(binp, endian);
					v = make_unpacked_uintval(rtx, tmp);
					binp += HAWK_SIZEOF(hawk_uintptr_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

			case 'f':
			{
				hawk_uint32_t x;
				float y;
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_uint32_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					x = unpack_uint32(binp, endian);
					HAWK_MEMCPY(&y, &x, HAWK_SIZEOF(y));
					v = hawk_rtx_makefltval(rtx, y);
					binp += HAWK_SIZEOF(hawk_uint32_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

		#if defined(HAWK_SIZEOF_UINT64_T) && (HAWK_SIZEOF_UINT64_T > 0)
			case 'd':
			{
				hawk_uint64_t x;
				double y;
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_uint64_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					x = unpack_uint64(binp, endian);
					HAWK_MEMCPY(&y, &x, HAWK_SIZEOF(y));
					v = hawk_rtx_makefltval(rtx, y);
					binp += HAWK_SIZEOF(hawk_uint64_t);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}
		#endif

			case 'c':
			{
				UNPACK_CHECK_ARG_AND_DATA(rep_cnt, HAWK_SIZEOF(hawk_uint8_t));
				for (rc = 0; rc < rep_cnt; rc++)
				{
					v = hawk_rtx_makebchrval(rtx, *binp++);
					if (HAWK_UNLIKELY(!v)) goto oops_internal;
					hawk_rtx_refupval_inline(rtx, v);
					n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
					hawk_rtx_refdownval_inline(rtx, v);
					if (n <= -1) goto oops_internal;
				}
				break;
			}

			case 's':
			case 'p':
			{
				UNPACK_CHECK_ARG_AND_DATA(1, 1);
				v = hawk_rtx_makembsvalwithbchars(rtx, (const hawk_bch_t*)binp, rep_cnt);
				binp += rep_cnt;
				if (HAWK_UNLIKELY(!v)) goto oops_internal;
				hawk_rtx_refupval_inline(rtx, v);
				n = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, arg_idx++), v);
				hawk_rtx_refdownval_inline(rtx, v);
				if (n <= -1) goto oops_internal;
				break;
			}

			default:
				if (hawk_is_ooch_digit(*fmtp))
				{
					if (!rep_set)
					{
						rep_cnt = 0;
						rep_set = 1;
					}
					if (rep_cnt > (HAWK_TYPE_MAX(hawk_oow_t) - (*fmtp - '0')) / 10)
						return set_error_on_sys_list(rtx, &rdp->sys_list, HAWK_EINVAL, HAWK_T("repeat count too large"));
					rep_cnt = rep_cnt * 10 + (*fmtp - '0');
				}
				else if (!hawk_is_ooch_space(*fmtp))
				{
					return set_error_on_sys_list(rtx, &rdp->sys_list, HAWK_EINVAL, HAWK_T("invalid specifier - %jc"), *fmtp);
				}
				break;
		}

		if (!hawk_is_ooch_digit(*fmtp) && !hawk_is_ooch_space(*fmtp))
		{
			rep_cnt = 1;
			rep_set = 0;
		}
	}

	return 0;

oops_internal:
	return copy_error_to_sys_list(rtx, &rdp->sys_list);
}

/*
 sys::pack(bin, "i 5s h", 10, "hello", -20);
 printf ("%W\n", bin);
*/
static int fnc_pack (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	rtx_data_t* rdp = rtx_to_data(rtx, fi);
	hawk_val_t* a0;
	hawk_oocs_t fmt;
	hawk_int_t rx = 0;

	if (HAWK_UNLIKELY(!rdp)) return -1;
	a0 = hawk_rtx_getarg(rtx, 1);
	fmt.ptr = hawk_rtx_getvaloocstr(rtx, a0, &fmt.len);
	if (HAWK_UNLIKELY(!fmt.ptr))
	{
	fail:
		rx = copy_error_to_sys_list(rtx, &rdp->sys_list);
	}
	else
	{
		rx = pack_data(rtx, &fmt, fi, rdp);
		hawk_rtx_freevaloocstr(rtx, a0, fmt.ptr);

		if (rx >= 0)
		{
			hawk_val_t* tmp;
			int x;

			tmp = hawk_rtx_makembsvalwithbchars(rtx, (const hawk_bch_t*)rdp->pack.ptr, rdp->pack.len);
			if (HAWK_UNLIKELY(!tmp)) goto fail;

			hawk_rtx_refupval_inline(rtx, tmp);
			x = hawk_rtx_setrefval(rtx, (hawk_val_ref_t*)hawk_rtx_getarg(rtx, 0), tmp);
			hawk_rtx_refdownval_inline(rtx, tmp);
			if (x <= -1) goto fail;
		}
	}

	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;
}

/* sys::unpack(@b"\x00\x11\x12\x13\x14\x15", "h h h", a, b, c);
 * print a, b, c;
 */
static int fnc_unpack (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	rtx_data_t* rdp = rtx_to_data(rtx, fi);
	hawk_val_t* a0, * a1;
	hawk_oocs_t fmt;
	hawk_bcs_t bin;
	hawk_int_t rx = 0;

	if (HAWK_UNLIKELY(!rdp)) return -1;
	fmt.ptr = HAWK_NULL;
	bin.ptr = HAWK_NULL;

	a0 = hawk_rtx_getarg(rtx, 0);
	a1 = hawk_rtx_getarg(rtx, 1);

	bin.ptr = hawk_rtx_getvalbcstr(rtx, a0, &bin.len);
	if (HAWK_UNLIKELY(!bin.ptr)) goto fail;

	fmt.ptr = hawk_rtx_getvaloocstr(rtx, a1, &fmt.len);
	if (HAWK_UNLIKELY(!fmt.ptr)) goto fail;

	rx = unpack_data(rtx, &bin, &fmt, fi, rdp);

	hawk_rtx_freevaloocstr(rtx, a1, fmt.ptr); fmt.ptr = HAWK_NULL;
	hawk_rtx_freevalbcstr(rtx, a0, bin.ptr); bin.ptr = HAWK_NULL;

done:
	hawk_rtx_setretval(rtx, hawk_rtx_makeintval_inline(rtx, rx));
	return 0;

fail:
	rx = copy_error_to_sys_list(rtx, &rdp->sys_list);
	if (bin.ptr) hawk_rtx_freevalbcstr(rtx, a0, bin.ptr);
	if (fmt.ptr) hawk_rtx_freevaloocstr(rtx, a1, fmt.ptr);
	goto done;
}

/* ----------------------------------------------------------------------- */
static int fnc_basename (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_val_t* a0, * tmp;
	hawk_oocs_t path;
	const hawk_ooch_t* ptr;

	a0 = hawk_rtx_getarg(rtx, 0);

	path.ptr = hawk_rtx_getvaloocstr(rtx, a0, &path.len);
	if (HAWK_UNLIKELY(!path.ptr)) return -1;

	ptr = hawk_get_base_name_oochars(path.ptr, path.len);

	tmp = hawk_rtx_makestrvalwithoochars(rtx, ptr, path.len - (ptr - path.ptr));
	hawk_rtx_freevaloocstr(rtx, a0, path.ptr);
	if (HAWK_UNLIKELY(!tmp)) return -1;

	hawk_rtx_setretval(rtx, tmp);
	return 0;
}

static int fnc_dirname (hawk_rtx_t* rtx, const hawk_fnc_info_t* fi)
{
	hawk_val_t* a0, * tmp;
	hawk_oocs_t path;
	const hawk_ooch_t* ptr;
	hawk_oow_t len;

	a0 = hawk_rtx_getarg(rtx, 0);

	path.ptr = hawk_rtx_getvaloocstr(rtx, a0, &path.len);
	if (HAWK_UNLIKELY(!path.ptr)) return -1;

	ptr = hawk_get_base_name_oochars(path.ptr, path.len);

	len = ptr - path.ptr;
	/* keep an absolute drive root; "C:" means the drive's current directory. */
	if (len > 1 && !(len == 3 && HAWK_IS_PATH_DRIVE(path.ptr))) len--;
	tmp = hawk_rtx_makestrvalwithoochars(rtx, path.ptr, len);
	hawk_rtx_freevaloocstr(rtx, a0, path.ptr);
	if (HAWK_UNLIKELY(!tmp)) return -1;

	hawk_rtx_setretval(rtx, tmp);
	return 0;
}

/* ----------------------------------------------------------------------- */

#define A_MAX HAWK_TYPE_MAX(hawk_oow_t)

static hawk_mod_fnc_tab_t fnctab[] =
{
	/* keep this table sorted for binary search in query(). */

#if defined(WCOREDUMP)
	{ HAWK_T("WCOREDUMP"),   { { 1, 1, HAWK_NULL       }, fnc_wcoredump,   0  } },
#endif
	{ HAWK_T("WEXITSTATUS"), { { 1, 1, HAWK_NULL       }, fnc_wexitstatus, 0  } },
	{ HAWK_T("WIFEXITED"),   { { 1, 1, HAWK_NULL       }, fnc_wifexited,   0  } },
	{ HAWK_T("WIFSIGNALED"), { { 1, 1, HAWK_NULL       }, fnc_wifsignaled, 0  } },
	{ HAWK_T("WTERMSIG"),    { { 1, 1, HAWK_NULL       }, fnc_wtermsig,    0  } },
	{ HAWK_T("accept"),      { { 1, 3, HAWK_T("vvr")   }, fnc_accept,      0  } },
	{ HAWK_T("addtomux"),    { { 3, 4, HAWK_NULL       }, fnc_addtomux,    0  } },
	{ HAWK_T("basename"),    { { 1, 1, HAWK_NULL       }, fnc_basename,    0  } },
	{ HAWK_T("bind"),        { { 2, 2, HAWK_NULL       }, fnc_bind,        0  } },
	{ HAWK_T("chmod"),       { { 2, 2, HAWK_NULL       }, fnc_chmod,       0  } },
	{ HAWK_T("chroot"),      { { 1, 1, HAWK_NULL       }, fnc_chroot,      0  } },
	{ HAWK_T("close"),       { { 1, 2, HAWK_NULL       }, fnc_close,       0  } },
	{ HAWK_T("closedir"),    { { 1, 1, HAWK_NULL       }, fnc_closedir,    0  } },
	{ HAWK_T("closelog"),    { { 0, 0, HAWK_NULL       }, fnc_closelog,    0  } },
	{ HAWK_T("closemux"),    { { 1, 1, HAWK_NULL       }, fnc_closemux,    0  } },
	{ HAWK_T("connect"),     { { 2, 2, HAWK_NULL       }, fnc_connect,     0  } },
	{ HAWK_T("delfrommux"),  { { 2, 2, HAWK_NULL       }, fnc_delfrommux,  0  } },
	{ HAWK_T("dirname"),     { { 1, 1, HAWK_NULL       }, fnc_dirname,     0  } },
	{ HAWK_T("dup"),         { { 1, 3, HAWK_NULL       }, fnc_dup,         0  } },
	{ HAWK_T("errmsg"),      { { 0, 0, HAWK_NULL       }, fnc_errmsg,      0  } },
	{ HAWK_T("fchmod"),      { { 2, 2, HAWK_NULL       }, fnc_fchmod,      0  } },
	{ HAWK_T("fchown"),      { { 3, 3, HAWK_NULL       }, fnc_fchown,      0  } },
	{ HAWK_T("fcntl"),       { { 2, 3, HAWK_NULL       }, fnc_fcntl,       0  } },
	{ HAWK_T("flock"),       { { 5, 6, HAWK_T("vvvvvr")}, fnc_flock,       0  } },
	{ HAWK_T("fork"),        { { 0, 0, HAWK_NULL       }, fnc_fork,        0  } },
	{ HAWK_T("fseek"),       { { 3, 3, HAWK_NULL       }, fnc_fseek,       0  } },
	{ HAWK_T("getegid"),     { { 0, 0, HAWK_NULL       }, fnc_getegid,     0  } },
	{ HAWK_T("getenv"),      { { 2, 2, HAWK_T("vr")    }, fnc_getenv,      0  } },
	{ HAWK_T("geteuid"),     { { 0, 0, HAWK_NULL       }, fnc_geteuid,     0  } },
	{ HAWK_T("getgid"),      { { 0, 0, HAWK_NULL       }, fnc_getgid,      0  } },
	{ HAWK_T("getifcfg"),    { { 3, 3, HAWK_T("vvr")   }, fnc_getifcfg,    0  } },
	{ HAWK_T("getmuxevt"),   { { 4, 4, HAWK_T("vvrr")  }, fnc_getmuxevt,   0  } },
	{ HAWK_T("getnwifcfg"),  { { 3, 3, HAWK_T("vvr")   }, fnc_getifcfg,    0  } }, /* backward compatibility */
	{ HAWK_T("getpgid"),     { { 0, 1, HAWK_NULL       }, fnc_getpgid,     0  } },
	{ HAWK_T("getpid"),      { { 0, 0, HAWK_NULL       }, fnc_getpid,      0  } },
	{ HAWK_T("getppid"),     { { 0, 0, HAWK_NULL       }, fnc_getppid,     0  } },
	{ HAWK_T("gettid"),      { { 0, 0, HAWK_NULL       }, fnc_gettid,      0  } },
	{ HAWK_T("gettime"),     { { 0, 1, HAWK_T("r")     }, fnc_gettime,     0  } },
	{ HAWK_T("getuid"),      { { 0, 0, HAWK_NULL       }, fnc_getuid,      0  } },
	{ HAWK_T("grantpt"),     { { 1, 1, HAWK_NULL       }, fnc_grantpt,     0  } },
	{ HAWK_T("isatty"),      { { 1, 1, HAWK_NULL       }, fnc_isatty,      0  } },
	{ HAWK_T("kill"),        { { 2, 2, HAWK_NULL       }, fnc_kill,        0  } },
	{ HAWK_T("listen"),      { { 2, 2, HAWK_NULL       }, fnc_listen,      0  } },
	{ HAWK_T("login_tty"),   { { 1, 1, HAWK_NULL       }, fnc_login_tty,   0  } },
	{ HAWK_T("mkdir"),       { { 1, 2, HAWK_NULL       }, fnc_mkdir,       0  } },
	{ HAWK_T("mktime"),      { { 0, 1, HAWK_NULL       }, fnc_mktime,      0  } },
	{ HAWK_T("modinmux"),    { { 3, 3, HAWK_NULL       }, fnc_modinmux,    0  } },
	{ HAWK_T("open"),        { { 2, 3, HAWK_NULL       }, fnc_open,        0  } },
	{ HAWK_T("opendir"),     { { 1, 2, HAWK_NULL       }, fnc_opendir,     0  } },
	{ HAWK_T("openfd"),      { { 1, 1, HAWK_NULL       }, fnc_openfd,      0  } },
	{ HAWK_T("openlog"),     { { 3, 3, HAWK_NULL       }, fnc_openlog,     0  } },
	{ HAWK_T("openmux"),     { { 0, 0, HAWK_NULL       }, fnc_openmux,     0  } },
	{ HAWK_T("openpt"),      { { 1, 1, HAWK_NULL       }, fnc_openpt,      0  } },
	{ HAWK_T("openpty"),     { { 2, 2, HAWK_T("rr")    }, fnc_openpty,     0  } },
	{ HAWK_T("pack"),        { { 2, A_MAX, HAWK_T("rv")}, fnc_pack,        0 } },
	{ HAWK_T("pipe"),        { { 2, 3, HAWK_T("rrv")   }, fnc_pipe,        0  } },
	{ HAWK_T("ptsname"),     { { 2, 2, HAWK_T("vr")    }, fnc_ptsname,     0  } },
	{ HAWK_T("raise"),       { { 1, 1, HAWK_NULL       }, fnc_raise,       0  } },
	{ HAWK_T("read"),        { { 2, 4, HAWK_T("vrvv")  }, fnc_read,        0  } },
	{ HAWK_T("readdir"),     { { 2, 2, HAWK_T("vr")    }, fnc_readdir,     0  } },
	{ HAWK_T("recvfrom"),    { { 2, 4, HAWK_T("vrvr")  }, fnc_recvfrom,    0  } },
	{ HAWK_T("resetdir"),    { { 2, 2, HAWK_NULL       }, fnc_resetdir,    0  } },
	{ HAWK_T("rmdir"),       { { 1, 1, HAWK_NULL       }, fnc_rmdir,       0  } },
	{ HAWK_T("sendto"),      { { 2, 3, HAWK_NULL       }, fnc_sendto,      0  } },
	{ HAWK_T("setpgid"),     { { 2, 2, HAWK_NULL       }, fnc_setpgid,     0  } },
	{ HAWK_T("setsid"),      { { 0, 0, HAWK_NULL       }, fnc_setsid,      0  } },
	{ HAWK_T("setsockopt"),  { { 4, 4, HAWK_NULL       }, fnc_setsockopt,  0  } },
	{ HAWK_T("settime"),     { { 1, 1, HAWK_NULL       }, fnc_settime,     0  } },
	{ HAWK_T("shutdown"),    { { 2, 2, HAWK_NULL       }, fnc_shutdown,    0  } },
	{ HAWK_T("signal"),      { { 2, 2, HAWK_NULL       }, fnc_signal,      0  } },
	{ HAWK_T("sleep"),       { { 1, 1, HAWK_NULL       }, fnc_sleep,       0  } },
	{ HAWK_T("sockaddrdom"), { { 1, 1, HAWK_NULL       }, fnc_sockaddrdom, 0  } },
	{ HAWK_T("socket"),      { { 3, 3, HAWK_NULL       }, fnc_socket,      0  } },
	{ HAWK_T("stat"),        { { 2, 2, HAWK_T("vr")    }, fnc_stat,        0  } },
	{ HAWK_T("strftime"),    { { 2, 3, HAWK_NULL       }, fnc_strftime,    0  } },
	{ HAWK_T("symlink"),     { { 2, 2, HAWK_NULL       }, fnc_symlink,     0  } },
	{ HAWK_T("system"),      { { 1, 1, HAWK_NULL       }, fnc_system,      0  } },
	{ HAWK_T("systime"),     { { 0, 1, HAWK_T("r")     }, fnc_gettime,     0  } }, /* alias to gettime() */
	{ HAWK_T("tcflush"),     { { 2, 2, HAWK_NULL       }, fnc_tcflush,     0  } },
	{ HAWK_T("tcgetattr"),   { { 2, 2, HAWK_T("vr")    }, fnc_tcgetattr,   0  } },
	{ HAWK_T("tcgetpgrp"),   { { 1, 1, HAWK_NULL       }, fnc_tcgetpgrp,   0  } },
	{ HAWK_T("tcgetwinsize"), { { 2, 2, HAWK_T("vr")    }, fnc_tcgetwinsize,0  } },
	{ HAWK_T("tcsetattr"),   { { 3, 3, HAWK_NULL       }, fnc_tcsetattr,   0  } },
	{ HAWK_T("tcsetpgrp"),   { { 2, 2, HAWK_NULL       }, fnc_tcsetpgrp,   0  } },
	{ HAWK_T("tcsetraw"),    { { 1, 1, HAWK_NULL       }, fnc_tcsetraw,    0  } },
	{ HAWK_T("tcsetwinsize"), { { 2, 2, HAWK_NULL       }, fnc_tcsetwinsize,0  } },
	{ HAWK_T("tempname"),    { { 0, 1, HAWK_NULL       }, fnc_tempname,    0  } },
	{ HAWK_T("ttyname"),     { { 2, 2, HAWK_T("vr")    }, fnc_ttyname,     0  } },
	{ HAWK_T("uname"),       { { 0, 0, HAWK_NULL       }, fnc_uname,       0  } },
	{ HAWK_T("unlink"),      { { 1, 1, HAWK_NULL       }, fnc_unlink,      0  } },
	{ HAWK_T("unlockpt"),    { { 1, 1, HAWK_NULL       }, fnc_unlockpt,    0  } },
	{ HAWK_T("unpack"),      { { 2, A_MAX, HAWK_T("vvr")  }, fnc_unpack,   0  } },
	{ HAWK_T("wait"),        { { 1, 3, HAWK_T("vrv")   }, fnc_wait,        0  } },
	{ HAWK_T("waitonmux"),   { { 2, 2, HAWK_T("vv")    }, fnc_waitonmux,   0  } },
	{ HAWK_T("write"),       { { 2, 4, HAWK_NULL       }, fnc_write,       0  } },
	{ HAWK_T("writelog"),    { { 2, 2, HAWK_NULL       }, fnc_writelog,    0  } }
};

#if !defined(SIGHUP)
#	define SIGHUP 1
#endif
#if !defined(SIGINT)
#	define SIGINT 2
#endif
#if !defined(SIGQUIT)
#	define SIGQUIT 3
#endif
#if !defined(SIGABRT)
#	define SIGABRT 6
#endif
#if !defined(SIGSEGV)
#	define SIGSEGV 11
#endif
#if !defined(SIGALRM)
#	define SIGALRM 14
#endif
#if !defined(SIGTERM)
#	define SIGTERM 15
#endif

static hawk_mod_int_tab_t inttab[] =
{
	/* keep this table sorted for binary search in query(). */

	{ HAWK_T("AF_INET"),            { AF_INET } },
#if defined(AF_INET6)
	{ HAWK_T("AF_INET6"),           { AF_INET6 } },
#endif

	{ HAWK_T("C_KEEPFD"),           { CLOSE_KEEPFD } },

	{ HAWK_T("DIR_SKIPSPCDIR"),     { HAWK_DIR_SKIPSPCDIR } },
	{ HAWK_T("DIR_SORT"),           { HAWK_DIR_SORT } },

#if defined(FD_CLOEXEC)
	{ HAWK_T("FD_CLOEXEC"),         { FD_CLOEXEC } },
#endif

#if defined(F_RDLCK) && defined(F_UNLCK) && defined(F_WRLCK)
	{ HAWK_T("FLOCK_GET"),          { FLOCK_GET } }, /* bitwise-OR with another FLOCK_READ/WRITE/WAIT value */
	{ HAWK_T("FLOCK_READ"),         { F_RDLCK } },
	{ HAWK_T("FLOCK_UNLOCK"),       { F_UNLCK } },
	{ HAWK_T("FLOCK_WAIT"),         { FLOCK_WAIT } }, /* bitwise-OR with another FLOCK_READ/WRITE/WAIT value */
	{ HAWK_T("FLOCK_WRITE"),        { F_WRLCK } },
#endif

#if defined(F_GETFD)
	{ HAWK_T("F_GETFD"),            { F_GETFD } },
#endif
#if defined(F_GETFL)
	{ HAWK_T("F_GETFL"),            { F_GETFL } },
#endif
#if defined(F_SETFD)
	{ HAWK_T("F_SETFD"),            { F_SETFD } },
#endif
#if defined(F_SETFL)
	{ HAWK_T("F_SETFL"),            { F_SETFL } },
#endif

	{ HAWK_T("IFCFG_IN4"),          { HAWK_IFCFG_IN4 } },
	{ HAWK_T("IFCFG_IN6"),          { HAWK_IFCFG_IN6 } },

#if defined(ENABLE_SYSLOG) || defined(_WIN32)
	{ HAWK_T("LOG_FAC_AUTH"),       { LOG_AUTH } },
#if defined(LOG_AUTHPRIV)
	{ HAWK_T("LOG_FAC_AUTHPRIV"),   { LOG_AUTHPRIV } },
#else
	/* not defined on hp-ux 10.20 */
	{ HAWK_T("LOG_FAC_AUTHPRIV"),   { (10 << 3) } },
#endif
	{ HAWK_T("LOG_FAC_CRON"),       { LOG_CRON } },
	{ HAWK_T("LOG_FAC_DAEMON"),     { LOG_DAEMON } },
#if defined(LOG_FTP)
	{ HAWK_T("LOG_FAC_FTP"),        { LOG_FTP } },
#else
	{ HAWK_T("LOG_FAC_FTP"),        { (11 << 3)} },
#endif
	{ HAWK_T("LOG_FAC_KERN"),       { LOG_KERN } },
	{ HAWK_T("LOG_FAC_LOCAL0"),     { LOG_LOCAL0 } },
	{ HAWK_T("LOG_FAC_LOCAL1"),     { LOG_LOCAL1 } },
	{ HAWK_T("LOG_FAC_LOCAL2"),     { LOG_LOCAL2 } },
	{ HAWK_T("LOG_FAC_LOCAL3"),     { LOG_LOCAL3 } },
	{ HAWK_T("LOG_FAC_LOCAL4"),     { LOG_LOCAL4 } },
	{ HAWK_T("LOG_FAC_LOCAL5"),     { LOG_LOCAL5 } },
	{ HAWK_T("LOG_FAC_LOCAL6"),     { LOG_LOCAL6 } },
	{ HAWK_T("LOG_FAC_LOCAL7"),     { LOG_LOCAL7 } },
	{ HAWK_T("LOG_FAC_LPR"),        { LOG_LPR } },
	{ HAWK_T("LOG_FAC_MAIL"),       { LOG_MAIL } },
	{ HAWK_T("LOG_FAC_NEWS"),       { LOG_NEWS } },
	{ HAWK_T("LOG_FAC_SYSLOG"),     { LOG_SYSLOG } },
	{ HAWK_T("LOG_FAC_USER"),       { LOG_USER } },
	{ HAWK_T("LOG_FAC_UUCP"),       { LOG_UUCP } },

	{ HAWK_T("LOG_OPT_CONS"),       { LOG_CONS } },
	{ HAWK_T("LOG_OPT_ISO8601"),    { SYS_LOG_OPT_ISO8601 } },
#if defined(LOG_NDELAY)
	{ HAWK_T("LOG_OPT_NDELAY"),     { LOG_NDELAY } },
#endif
	{ HAWK_T("LOG_OPT_NOWAIT"),     { LOG_NOWAIT } },
	{ HAWK_T("LOG_OPT_PID"),        { LOG_PID } },

	{ HAWK_T("LOG_PRI_ALERT"),      { LOG_ALERT } },
	{ HAWK_T("LOG_PRI_CRIT"),       { LOG_CRIT } },
	{ HAWK_T("LOG_PRI_DEBUG"),      { LOG_DEBUG } },
	{ HAWK_T("LOG_PRI_EMERG"),      { LOG_EMERG } },
	{ HAWK_T("LOG_PRI_ERR"),        { LOG_ERR } },
	{ HAWK_T("LOG_PRI_INFO"),       { LOG_INFO } },
	{ HAWK_T("LOG_PRI_NOTICE"),     { LOG_NOTICE } },
	{ HAWK_T("LOG_PRI_WARNING"),    { LOG_WARNING } },
#endif

	{ HAWK_T("MUX_EVT_ERR"),        { MUX_EVT_ERR } },
	{ HAWK_T("MUX_EVT_HUP"),        { MUX_EVT_HUP } },
	{ HAWK_T("MUX_EVT_IN"),         { MUX_EVT_IN } },
	{ HAWK_T("MUX_EVT_ONESHOT"),    { MUX_EVT_ONESHOT } },
	{ HAWK_T("MUX_EVT_OUT"),        { MUX_EVT_OUT } },
	{ HAWK_T("MUX_FLAG_NOAUTODEL"), { MUX_FLAG_NOAUTODEL } },

	{ HAWK_T("NWIFCFG_IN4"),  { HAWK_IFCFG_IN4 } }, /* for backward compatibility */
	{ HAWK_T("NWIFCFG_IN6"),  { HAWK_IFCFG_IN6 } }, /* for backward compatibility */

#if defined(O_APPEND)
	{ HAWK_T("O_APPEND"),     { O_APPEND } },
#endif
#if defined(O_ASYNC)
	{ HAWK_T("O_ASYNC"),      { O_ASYNC } },
#endif
#if defined(O_CLOEXEC)
	{ HAWK_T("O_CLOEXEC"),    { O_CLOEXEC } },
#endif
#if defined(O_CREAT)
	{ HAWK_T("O_CREAT"),      { O_CREAT } },
#endif
#if defined(O_DIRECTORY)
	{ HAWK_T("O_DIRECTORY"),  { O_DIRECTORY } },
#endif
#if defined(O_DSYNC)
	{ HAWK_T("O_DSYNC"),      { O_DSYNC } },
#endif
#if defined(O_EXCL)
	{ HAWK_T("O_EXCL"),       { O_EXCL } },
#endif
#if defined(O_NOATIME)
	{ HAWK_T("O_NOATIME"),    { O_NOATIME} },
#endif
#if defined(O_NOCTTY)
	{ HAWK_T("O_NOCTTY"),     { O_NOCTTY} },
#endif
#if defined(O_NOFOLLOW)
	{ HAWK_T("O_NOFOLLOW"),   { O_NOFOLLOW } },
#endif
#if defined(O_NONBLOCK)
	{ HAWK_T("O_NONBLOCK"),   { O_NONBLOCK } },
#endif
#if defined(O_RDONLY)
	{ HAWK_T("O_RDONLY"),     { O_RDONLY } },
#endif
#if defined(O_RDWR)
	{ HAWK_T("O_RDWR"),       { O_RDWR } },
#endif
#if defined(O_SYNC)
	{ HAWK_T("O_SYNC"),       { O_SYNC } },
#endif
#if defined(O_TRUNC)
	{ HAWK_T("O_TRUNC"),      { O_TRUNC } },
#endif
#if defined(O_WRONLY)
	{ HAWK_T("O_WRONLY"),     { O_WRONLY } },
#endif

	{ HAWK_T("RC_EACCES"),       { -HAWK_EACCES } },
	{ HAWK_T("RC_EAGAIN"),       { -HAWK_EAGAIN } },
	{ HAWK_T("RC_EBUFFULL"),     { -HAWK_EBUFFULL} },
	{ HAWK_T("RC_EBUSY"),        { -HAWK_EBUSY} },
	{ HAWK_T("RC_ECHILD"),       { -HAWK_ECHILD } },
	{ HAWK_T("RC_EECERR"),       { -HAWK_EECERR } },
	{ HAWK_T("RC_EEXIST"),       { -HAWK_EEXIST } },
	{ HAWK_T("RC_EINPROG"),      { -HAWK_EINPROG } },
	{ HAWK_T("RC_EINTERN"),      { -HAWK_EINTERN } },
	{ HAWK_T("RC_EINTR"),        { -HAWK_EINTR } },
	{ HAWK_T("RC_EINVAL"),       { -HAWK_EINVAL } },
	{ HAWK_T("RC_EIOERR"),       { -HAWK_EIOERR } },
	{ HAWK_T("RC_EISDIR"),       { -HAWK_EISDIR } },
	{ HAWK_T("RC_ENOENT"),       { -HAWK_ENOENT } },
	{ HAWK_T("RC_ENOHND"),       { -HAWK_ENOHND } },
	{ HAWK_T("RC_ENOIMPL"),      { -HAWK_ENOIMPL } },
	{ HAWK_T("RC_ENOMEM"),       { -HAWK_ENOMEM } },
	{ HAWK_T("RC_ENOSUP"),       { -HAWK_ENOSUP } },
	{ HAWK_T("RC_ENOTDIR"),      { -HAWK_ENOTDIR } },
	{ HAWK_T("RC_EOTHER"),       { -HAWK_EOTHER } },
	{ HAWK_T("RC_EPERM"),        { -HAWK_EPERM } },
	{ HAWK_T("RC_EPIPE"),        { -HAWK_EPIPE } },
	{ HAWK_T("RC_ESTATE"),       { -HAWK_ESTATE } },
	{ HAWK_T("RC_ESYSERR"),      { -HAWK_ESYSERR } },
	{ HAWK_T("RC_ETMOUT"),       { -HAWK_ETMOUT } },

	{ HAWK_T("SEEK_CUR"),        { SEEK_CUR } },
	{ HAWK_T("SEEK_END"),        { SEEK_END } },
	{ HAWK_T("SEEK_SET"),        { SEEK_SET } },

#if defined(SHUT_RD)
	{ HAWK_T("SHUT_RD"),         { SHUT_RD } },
#else
	{ HAWK_T("SHUT_RD"),         { 0 } },
#endif
#if defined(SHUT_RDWR)
	{ HAWK_T("SHUT_RDWR"),       { SHUT_RDWR } },
#else
	{ HAWK_T("SHUT_RDWR"),       { 2 } },
#endif
#if defined(SHUT_WR)
	{ HAWK_T("SHUT_WR"),         { SHUT_WR } },
#else
	{ HAWK_T("SHUT_WR"),         { 1 } },
#endif

	{ HAWK_T("SIGABRT"),         { SIGABRT } },
	{ HAWK_T("SIGALRM"),         { SIGALRM } },
	{ HAWK_T("SIGHUP"),          { SIGHUP } },
	{ HAWK_T("SIGINT"),          { SIGINT } },
	{ HAWK_T("SIGKILL"),         { SIGKILL } },
	{ HAWK_T("SIGQUIT"),         { SIGQUIT } },
	{ HAWK_T("SIGSEGV"),         { SIGSEGV } },
	{ HAWK_T("SIGTERM"),         { SIGTERM } },

	{ HAWK_T("SIZEOF_FLT"),      { HAWK_SIZEOF_FLT_T } },
	{ HAWK_T("SIZEOF_FLTBAS"),   { HAWK_SIZEOF_FLTBAS_T } },
	{ HAWK_T("SIZEOF_FLTMAX"),   { HAWK_SIZEOF_FLTMAX_T } },
	{ HAWK_T("SIZEOF_INT"),      { HAWK_SIZEOF_INT_T } },
	{ HAWK_T("SIZEOF_INTMAX"),   { HAWK_SIZEOF_INTMAX_T } },
	{ HAWK_T("SIZEOF_INTPTR"),   { HAWK_SIZEOF_INTPTR_T } },


	{ HAWK_T("SOCK_CLOEXEC"),    { X_SOCK_CLOEXEC } },
	{ HAWK_T("SOCK_DGRAM"),      { SOCK_DGRAM } },
	{ HAWK_T("SOCK_NONBLOCK"),   { X_SOCK_NONBLOCK } },
	{ HAWK_T("SOCK_STREAM"),     { SOCK_STREAM } },

	{ HAWK_T("SOL_SOCKET"),      { SOL_SOCKET } },

	{ HAWK_T("SO_BROADCAST"),    { SO_BROADCAST } },
	{ HAWK_T("SO_DONTROUTE"),    { SO_DONTROUTE } },
	{ HAWK_T("SO_KEEPALIVE"),    { SO_KEEPALIVE } },
	{ HAWK_T("SO_RCVBUF"),       { SO_RCVBUF } },
	{ HAWK_T("SO_RCVTIMEO"),     { SO_RCVTIMEO } },
	{ HAWK_T("SO_REUSEADDR"),    { SO_REUSEADDR } },
	{ HAWK_T("SO_REUSEPORT"),    { X_SO_REUSEPORT } },
	{ HAWK_T("SO_SNDBUF"),       { SO_SNDBUF } },
	{ HAWK_T("SO_SNDTIMEO"),     { SO_SNDTIMEO } },

	{ HAWK_T("STRFTIME_UTC"),    { STRFTIME_UTC } },

#if defined(VDISCARD)
	{ HAWK_T("TC_CC_VDISCARD"),  { VDISCARD } },
#endif
#if defined(VEOF)
	{ HAWK_T("TC_CC_VEOF"),      { VEOF } },
#endif
#if defined(VEOL)
	{ HAWK_T("TC_CC_VEOL"),      { VEOL } },
#endif
#if defined(VEOL2)
	{ HAWK_T("TC_CC_VEOL2"),     { VEOL2 } },
#endif
#if defined(VERASE)
	{ HAWK_T("TC_CC_VERASE"),    { VERASE } },
#endif
#if defined(VINTR)
	{ HAWK_T("TC_CC_VINTR"),     { VINTR } },
#endif
#if defined(VKILL)
	{ HAWK_T("TC_CC_VKILL"),     { VKILL } },
#endif
#if defined(VLNEXT)
	{ HAWK_T("TC_CC_VLNEXT"),    { VLNEXT } },
#endif
#if defined(VMIN)
	{ HAWK_T("TC_CC_VMIN"),      { VMIN } },
#endif
#if defined(VQUIT)
	{ HAWK_T("TC_CC_VQUIT"),     { VQUIT } },
#endif
#if defined(VREPRINT)
	{ HAWK_T("TC_CC_VREPRINT"),  { VREPRINT } },
#endif
#if defined(VSTART)
	{ HAWK_T("TC_CC_VSTART"),    { VSTART } },
#endif
#if defined(VSTOP)
	{ HAWK_T("TC_CC_VSTOP"),     { VSTOP } },
#endif
#if defined(VSUSP)
	{ HAWK_T("TC_CC_VSUSP"),     { VSUSP } },
#endif
#if defined(VSWTC)
	{ HAWK_T("TC_CC_VSWTC"),     { VSWTC } },  /* hard to define with an alternative value when it's not available */
#endif
#if defined(VTIME)
	{ HAWK_T("TC_CC_VTIME"),     { VTIME } },
#endif
#if defined(VWERASE)
	{ HAWK_T("TC_CC_VWERASE"),   { VWERASE } },
#endif

#if defined(B0)
	{ HAWK_T("TC_CFLAG_B0"),      { B0 } },
#endif
#if defined(B110)
	{ HAWK_T("TC_CFLAG_B110"),    { B110 } },
#endif
#if defined(B115200)
	{ HAWK_T("TC_CFLAG_B115200"), { B115200 } },
#endif
#if defined(B1200)
	{ HAWK_T("TC_CFLAG_B1200"),   { B1200 } },
#endif
#if defined(B134)
	{ HAWK_T("TC_CFLAG_B134"),    { B134 } },
#endif
#if defined(B150)
	{ HAWK_T("TC_CFLAG_B150"),    { B150 } },
#endif
#if defined(B1800)
	{ HAWK_T("TC_CFLAG_B1800"),   { B1800 } },
#endif
#if defined(B19200)
	{ HAWK_T("TC_CFLAG_B19200"),  { B19200 } },
#endif
#if defined(B200)
	{ HAWK_T("TC_CFLAG_B200"),    { B200 } },
#endif
#if defined(B230400)
	{ HAWK_T("TC_CFLAG_B230400"), { B230400 } },
#endif
#if defined(B2400)
	{ HAWK_T("TC_CFLAG_B2400"),   { B2400 } },
#endif
#if defined(B300)
	{ HAWK_T("TC_CFLAG_B300"),    { B300 } },
#endif
#if defined(B38400)
	{ HAWK_T("TC_CFLAG_B38400"),  { B38400 } },
#endif
#if defined(B460800)
	{ HAWK_T("TC_CFLAG_B460800"), { B460800 } },
#endif
#if defined(B4800)
	{ HAWK_T("TC_CFLAG_B4800"),   { B4800 } },
#endif
#if defined(B50)
	{ HAWK_T("TC_CFLAG_B50"),     { B50 } },
#endif
#if defined(B57600)
	{ HAWK_T("TC_CFLAG_B57600"),  { B57600 } },
#endif
#if defined(B600)
	{ HAWK_T("TC_CFLAG_B600"),    { B600 } },
#endif
#if defined(B75)
	{ HAWK_T("TC_CFLAG_B75"),     { B75 } },
#endif
#if defined(B921600)
	{ HAWK_T("TC_CFLAG_B921600"), { B921600 } },
#endif
#if defined(B9600)
	{ HAWK_T("TC_CFLAG_B9600"),   { B9600 } },
#endif

#if defined(CLOCAL)
	{ HAWK_T("TC_CFLAG_CLOCAL"),  { CLOCAL } },
#endif
#if defined(CREAD)
	{ HAWK_T("TC_CFLAG_CREAD"),   { CREAD } },
#endif
#if defined(CRTSCTS)
	{ HAWK_T("TC_CFLAG_CRTSCTS"), { CRTSCTS } },
#endif
#if defined(CS5)
	{ HAWK_T("TC_CFLAG_CS5"),     { CS5 } },
#endif
#if defined(CS6)
	{ HAWK_T("TC_CFLAG_CS6"),     { CS6 } },
#endif
#if defined(CS7)
	{ HAWK_T("TC_CFLAG_CS7"),     { CS7 } },
#endif
#if defined(CS8)
	{ HAWK_T("TC_CFLAG_CS8"),     { CS8 } },
#endif
#if defined(CSIZE)
	{ HAWK_T("TC_CFLAG_CSIZE"),   { CSIZE } },
#endif
#if defined(CSTOPB)
	{ HAWK_T("TC_CFLAG_CSTOPB"),  { CSTOPB } },
#endif
#if defined(HUPCL)
	{ HAWK_T("TC_CFLAG_HUPCL"),   { HUPCL } },
#endif
#if defined(PARENB)
	{ HAWK_T("TC_CFLAG_PARENB"),  { PARENB } },
#endif
#if defined(PARODD)
	{ HAWK_T("TC_CFLAG_PARODD"),  { PARODD } },
#endif

#if defined(BRKINT)
	{ HAWK_T("TC_IFLAG_BRKINT"), { BRKINT } },
#endif
#if defined(ICRNL)
	{ HAWK_T("TC_IFLAG_ICRNL"),  { ICRNL } },
#endif
#if defined(IGNBRK)
	{ HAWK_T("TC_IFLAG_IGNBRK"), { IGNBRK } },
#endif
#if defined(IGNCR)
	{ HAWK_T("TC_IFLAG_IGNCR"),  { IGNCR } },
#endif
#if defined(IGNPAR)
	{ HAWK_T("TC_IFLAG_IGNPAR"), { IGNPAR } },
#endif
#if defined(IMAXBEL)
	{ HAWK_T("TC_IFLAG_IMAXBEL"),{ IMAXBEL } },
#endif
#if defined(INLCR)
	{ HAWK_T("TC_IFLAG_INLCR"),  { INLCR } },
#endif
#if defined(INPCK)
	{ HAWK_T("TC_IFLAG_INPCK"),  { INPCK } },
#endif
#if defined(ISTRIP)
	{ HAWK_T("TC_IFLAG_ISTRIP"), { ISTRIP } },
#endif
	{ HAWK_T("TC_IFLAG_IUCLC"),  { X_IUCLC } },
	{ HAWK_T("TC_IFLAG_IUTF8"),  { X_IUTF8 } },
#if defined(IXANY)
	{ HAWK_T("TC_IFLAG_IXANY"),  { IXANY } },
#endif
#if defined(IXOFF)
	{ HAWK_T("TC_IFLAG_IXOFF"),  { IXOFF } },
#endif
#if defined(IXON)
	{ HAWK_T("TC_IFLAG_IXON"),   { IXON } },
#endif
#if defined(PARMRK)
	{ HAWK_T("TC_IFLAG_PARMRK"), { PARMRK } },
#endif

#if defined(TCIFLUSH)
	{ HAWK_T("TC_IFLUSH"),       { TCIFLUSH } },
#endif
#if defined(TCIOFLUSH)
	{ HAWK_T("TC_IOFLUSH"),      { TCIOFLUSH } },
#endif
#if defined(ECHO)
	{ HAWK_T("TC_LFLAG_ECHO"),   { ECHO  } },
#endif
#if defined(ECHOE)
	{ HAWK_T("TC_LFLAG_ECHOE"),  { ECHOE  } },
#endif
#if defined(ECHOK)
	{ HAWK_T("TC_LFLAG_ECHOK"),  { ECHOK  } },
#endif
#if defined(ECHONL)
	{ HAWK_T("TC_LFLAG_ECHONL"), { ECHONL  } },
#endif
#if defined(ICANON)
	{ HAWK_T("TC_LFLAG_ICANON"), { ICANON  } },
#endif
#if defined(ISIG)
	{ HAWK_T("TC_LFLAG_ISIG"),   { ISIG  } },
#endif
#if defined(NOFLSH)
	{ HAWK_T("TC_LFLAG_NOFLSH"), { NOFLSH  } },
#endif
#if defined(TOSTOP)
	{ HAWK_T("TC_LFLAG_TOSTOP"), { TOSTOP  } },
#endif

#if defined(OCRNL)
	{ HAWK_T("TC_OFLAG_OCRNL"),  { OCRNL  } },
#endif
#if defined(ONLCR)
	{ HAWK_T("TC_OFLAG_ONLCR"),  { ONLCR  } },
#endif
#if defined(ONLRET)
	{ HAWK_T("TC_OFLAG_ONLRET"), { ONLRET  } },
#endif
#if defined(ONOCR)
	{ HAWK_T("TC_OFLAG_ONOCR"),  { ONOCR  } },
#endif
	{ HAWK_T("TC_OFLAG_ONOEOT"), { X_ONOEOT  } },
#if defined(OPOST)
	{ HAWK_T("TC_OFLAG_OPOST"),  { OPOST  } },
#endif
	{ HAWK_T("TC_OFLAG_OXTABS"), { X_OXTABS  } },

#if defined(TCOFLUSH)
	{ HAWK_T("TC_OFLUSH"),       { TCOFLUSH } },
#endif

#if defined(TCSADRAIN)
	{ HAWK_T("TC_SADRAIN"),      { TCSADRAIN  } },
#endif
#if defined(TCSAFLUSH)
	{ HAWK_T("TC_SAFLUSH"),      { TCSAFLUSH } },
#endif
#if defined(TCSANOW)
	{ HAWK_T("TC_SANOW"),        { TCSANOW  } },
#endif

#if defined(WNOHANG)
	{ HAWK_T("WNOHANG"),         { WNOHANG } }
#endif
};

static int query (hawk_mod_t* mod, hawk_t* hawk, const hawk_ooch_t* name, hawk_mod_sym_t* sym)
{
	if (hawk_findmodsymfnc_noseterr(hawk, fnctab, HAWK_COUNTOF(fnctab), name, sym) >= 0) return 0;
	return hawk_findmodsymint(hawk, inttab, HAWK_COUNTOF(inttab), name, sym);
}

/* TODO: proper resource management */

static int init (hawk_mod_t* mod, hawk_rtx_t* rtx)
{
	mod_ctx_t* mctx = (mod_ctx_t*)mod->ctx;
	rtx_data_t rd, * rdp;
	hawk_rbt_pair_t* pair;

	HAWK_MEMSET(&rd, 0, HAWK_SIZEOF(rd));
	pair = hawk_rbt_insert(mctx->rtxtab, &rtx, HAWK_SIZEOF(rtx), &rd, HAWK_SIZEOF(rd));
	if (HAWK_UNLIKELY(!pair)) return -1;

	rdp = (rtx_data_t*)HAWK_RBT_VPTR(pair);
	__init_sys_list(rtx, &rdp->sys_list);
#if defined(__HAIKU__)
	rdp->sys_list.ctx.mktime_before_epoch = probe_mktime_before_epoch();
#endif
	rdp->mctx = mctx;

	rdp->pack.ptr = rdp->pack.__static_buf;
	rdp->pack.capa = HAWK_COUNTOF(rdp->pack.__static_buf);
	rdp->pack.len = 0;

	rdp->log.type = SYSLOG_LOCAL;
	rdp->log.syslog_opened = 0;
	rdp->log.sck = SYS_INVALID_SOCKET;

	return 0;
}

static void __fini_log (hawk_rtx_t* rtx, rtx_data_t* rdp)
{
#if defined(ENABLE_SYSLOG)
	if (rdp->log.syslog_opened)
	{
		/* closelog() only if openlog() has been called explicitly.
		 * if you call writelog() functions without openlog() and
		 * end yoru program without closelog(), the program may leak
		 * some resources created by the writelog() function. (e.g.
		 * socket to /dev/log) */
		closelog();
		rdp->log.syslog_opened = 0;
	}
#endif

	if (rdp->log.sck != SYS_INVALID_SOCKET)
	{
		close_sys_socket(rdp->log.sck);
		rdp->log.sck = SYS_INVALID_SOCKET;
	}

	if (rdp->log.dmsgbuf)
	{
		hawk_becs_close(rdp->log.dmsgbuf);
		rdp->log.dmsgbuf = HAWK_NULL;
	}

	if (rdp->log.ident)
	{
		hawk_rtx_freemem(rtx, rdp->log.ident);
		rdp->log.ident = HAWK_NULL;
	}
}

static void fini (hawk_mod_t* mod, hawk_rtx_t* rtx)
{
	/* TODO:
	for (each pid for rtx) kill (pid, SIGKILL);
	for (each pid for rtx) waitpid (pid, HAWK_NULL, 0);
	*/

	mod_ctx_t* mctx = (mod_ctx_t*)mod->ctx;
	hawk_rbt_pair_t* pair;

	/* garbage clean-up */
	pair = hawk_rbt_search(mctx->rtxtab, &rtx, HAWK_SIZEOF(rtx));
	if (pair)
	{
		rtx_data_t* rdp;

		rdp = (rtx_data_t*)HAWK_RBT_VPTR(pair);

		__fini_log(rtx, rdp);

		if (rdp->pack.ptr != rdp->pack.__static_buf) hawk_rtx_freemem(rtx, rdp->pack.ptr);

		{
			hawk_oow_t i;
			for (i = 0; i < rdp->sys_list.map.high; i++)
			{
				sys_node_t* node = rdp->sys_list.map.tab[i];
				if (node) free_sys_node(rtx, &rdp->sys_list, node, 0);
			}
		}

		__fini_sys_list(rtx, &rdp->sys_list);

		hawk_rbt_delete(mctx->rtxtab, &rtx, HAWK_SIZEOF(rtx));
	}
}

static void unload (hawk_mod_t* mod, hawk_t* hawk)
{
	mod_ctx_t* mctx = (mod_ctx_t*)mod->ctx;

	HAWK_ASSERT(HAWK_RBT_SIZE(mctx->rtxtab) == 0);
	hawk_rbt_close(mctx->rtxtab);

	hawk_freemem(hawk, mctx);
}

int hawk_mod_sys (hawk_mod_t* mod, hawk_t* hawk)
{
	hawk_rbt_t* rbt;
	mod_ctx_t* mctx;

	mod->query = query;
	mod->unload = unload;

	mod->init = init;
	mod->fini = fini;

	mctx = (mod_ctx_t*)hawk_callocmem(hawk, HAWK_SIZEOF(mod_ctx_t));
	if (HAWK_UNLIKELY(!mctx)) return -1;

	rbt = hawk_rbt_open(hawk_getgem(hawk), 0, 1, 1);
	if (HAWK_UNLIKELY(!rbt))
	{
		hawk_freemem(hawk, mctx);
		return -1;
	}
	hawk_rbt_setstyle(rbt, hawk_get_rbt_style(HAWK_RBT_STYLE_INLINE_COPIERS));

	mctx->rtxtab = rbt;

	/* attach the context to the module */
	mod->ctx = mctx;
	return 0;
}
