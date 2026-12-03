#ifndef __APPLE__
#define _XOPEN_SOURCE 700
#else
#define _DARWIN_C_SOURCE 1
#endif
#define _DEFAULT_SOURCE 1
#define _GNU_SOURCE 1

/* xy-mod.h must come first so it defines the module xy context used by the
 * XY_CALL dispatches in this translation unit */
#include <ttypt/xy-mod.h>
#include <ttypt/axil.h>
#include <ttypt/corm.h>
#include <ttypt/stele.h>

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
#define AXIL_TTY_IOS 1
#else
#define AXIL_TTY_IOS 0
#endif

#if defined(__has_include)
#if __has_include(<arpa/telnet.h>)
#include <arpa/telnet.h>
#endif
#else
#include <arpa/telnet.h>
#endif

#ifndef IAC
/* RFC 854 / RFC 855 / RFC 1073 telnet bytes (absent in iPhoneOS SDK) */
#define IAC         255
#define DONT        254
#define DO          253
#define WONT        252
#define WILL        251
#define SB          250
#define SE          240
#define TELOPT_ECHO 1
#define TELOPT_SGA  3
#define TELOPT_NAWS 31
#endif

#ifndef TELNET_CMD
#define TELNET_CMD(fd, ...) do { \
  unsigned char _tc[] = { __VA_ARGS__ }; \
  axil_write((fd), (void *)_tc, sizeof(_tc)); \
} while (0)
#endif

#include <errno.h>
#include <fcntl.h>
#ifndef _WIN32
#include <grp.h>
#include <pwd.h>
#if !AXIL_TTY_IOS
#if defined(__APPLE__) || defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__NetBSD__)
#include <util.h>
#else
#include <pty.h>
#endif
#endif
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <termios.h>
#include <ttypt/axil-tty-privsep.h>
#include "tty-privsep-crypto.h"
#endif
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* Fail-closed XY hook implemented by axil-auth (zero-coupled; returns 1 on
 * success, 0 when axil-auth is unloaded or the connection has no signed ticket). */
XY_DECL(int, auth_get_tty_ticket, int, fd, char *, out, size_t, len);

#ifdef _WIN32
struct winsize {
  unsigned short ws_row;
  unsigned short ws_col;
  unsigned short ws_xpixel;
  unsigned short ws_ypixel;
};
#endif

/* Explicit declarations for functions hidden by _XOPEN_SOURCE */
#if defined(__APPLE__) && !AXIL_TTY_IOS
int setgroups(int, const gid_t *);
int initgroups(const char *, int);
#endif
#ifdef __OpenBSD__
int setgroups(int, const gid_t *);
int initgroups(const char *, gid_t);
#endif

#ifndef AXIL_PREFIX
#define AXIL_PREFIX "/usr/local"
#endif

#ifndef AXIL_HTDOCS
#define AXIL_HTDOCS AXIL_PREFIX "/share/axil/htdocs"
#endif

/* The one route this module owns. on_axil_connect() claims a connection only
 * when the request path matches this, so that when axil-nd does xy_load() on
 * us we never touch its sockets: no telnet negotiation, no O_NONBLOCK, no
 * PTY, no per-connection state. Keep this and the axil_register_handler() call
 * in xy_install() in sync. */
#define AXIL_TTY_ROUTE "/tty"

/* OpenBSD may not define ECHOCTL */
#ifndef ECHOCTL
#define ECHOCTL 0
#endif

/* ------------------------------------------------------------------ */
/* Per-connection PTY state stored in the module corm maps             */
/* ------------------------------------------------------------------ */

/* Who is echoing on a socket right now. ECHO is not a property of the route or
 * of the connection, it is a property of whether a PTY exists, and the client
 * has to be told which or it either double-echoes or goes silent. These are the
 * only two legal states; ECHO_UNDECLARED is "we have not said anything yet". */
#define ECHO_UNDECLARED (-1)
#define ECHO_CLIENT     0  /* WONT ECHO: the client echoes for itself */
#define ECHO_PTY        1  /* WILL ECHO: the line discipline echoes */

struct mux_state {
  int            pty;        /* PTY master fd; -1 = none */
  int            pid;        /* child PID; -1 = none */
  int            priv_child; /* 1 = child owned by jailed privsep worker */
  int            auto_shell; /* spawn shell on first NAWS */
  int            owns_client;/* client connected to our GET:/tty route */
  int            echo_owner; /* ECHO_UNDECLARED / ECHO_CLIENT / ECHO_PTY */
  struct winsize wsz;
#ifndef _WIN32
  struct termios tty;
#endif
  /* axil_generation() of the connection this state belongs to. This map is
   * keyed by fd, and the kernel recycles fd numbers, so an entry that outlived
   * its connection -- one whose teardown hook was missed, or that a module
   * forgot to release -- would otherwise look live to whatever connection took
   * the number next. mux_get() compares this and refuses a mismatch, which
   * keeps a stale pty and its child shell from being driven by, or fed to, an
   * unrelated request. SECURITY.md S5.4. */
  unsigned long long gen;
};

/* The newest NAWS seen on a connection, plus the generation it belongs to, so
 * a window size cannot be applied to a later connection that reused the fd. */
struct mux_wsz {
  unsigned long long gen;
  struct winsize ws;
};

/* State who owns echoing on this socket, and only actually send an option when
 * the owner changes. ECHO_UNDECLARED is what makes the first statement go out
 * even when the owner is already ECHO_CLIENT: a socket with no PTY has to be
 * told WONT ECHO just as much as one with a PTY has to be told WILL ECHO, or the
 * guest types into nothing.
 *
 * This replaces a one-way `echo_sent` latch that could only ever mean "have we
 * said WILL ECHO", which cannot express the two things that actually happen on a
 * socket another module owns: there is no PTY until a command asks for one (nd
 * runs its game and its shell on one /nd socket), and a PTY that exits hands the
 * socket back to a client that has to start echoing again. */
static void
mux_state_echo(socket_t cfd, struct mux_state *s, int owner)
{
  if (s->echo_owner == owner)
    return;
  TELNET_CMD(cfd, IAC, owner == ECHO_PTY ? WILL : WONT, TELOPT_ECHO);
  s->echo_owner = owner;
}

/* fd (uint32) → struct mux_state */
static uint32_t mux_map;
/* pty_fd (uint32) → client_fd (uint32) reverse lookup */
static uint32_t mux_pty_map;
/* fd (uint32) → struct mux_wsz, the latest NAWS seen on that connection.
 * Deliberately separate from mux_map: a client negotiates its window size as
 * soon as its socket opens, which is long before any command (and therefore
 * any PTY) exists. On a route we do not own there is no mux_state at all, so
 * the geometry has to live somewhere that does not require one. */
static uint32_t mux_wsz_map;

static uint32_t mux_state_type;  /* corm type id for struct mux_state */
static uint32_t mux_wsz_type;    /* corm type id for struct mux_wsz */

static void mux_init(void);

/* Every accessor below re-checks the generation. The map key is the fd, which
 * is not an identity: a new connection can land on the number of one that just
 * closed. Returning NULL for a mismatch is what makes that safe -- the caller
 * then takes its "I do not own this descriptor" path instead of driving
 * somebody else's pty. SECURITY.md S5.4. */
static struct mux_state *
mux_get(socket_t fd)
{
  if (!mux_map)
    return NULL;
  struct mux_state *s = (struct mux_state *)corm_get(mux_map, &(uint32_t){(uint32_t)fd});
  if (s && s->gen != axil_generation(fd))
    return NULL;
  return s;
}

#ifndef _WIN32
static struct mux_wsz *
mux_wsz_get(socket_t fd)
{
  if (!mux_wsz_map)
    return NULL;
  struct mux_wsz *w = (struct mux_wsz *)corm_get(mux_wsz_map, &(uint32_t){(uint32_t)fd});
  if (w && w->gen != axil_generation(fd))
    return NULL;
  return w;
}
#endif

static void
mux_wsz_put(socket_t fd, const struct winsize *wsz)
{
  if (!mux_wsz_map)
    mux_init();
  struct mux_wsz w = { .gen = axil_generation(fd), .ws = *wsz };
  corm_put(mux_wsz_map, &(uint32_t){(uint32_t)fd}, &w);
}

static void
mux_wsz_del(socket_t fd)
{
  if (!mux_wsz_map)
    return;
  corm_del(mux_wsz_map, &(uint32_t){(uint32_t)fd});
}

static struct mux_state *
mux_put(socket_t fd, struct mux_state *s)
{
  if (!mux_map)
    mux_init();
  /* Stamp the identity of the connection this state is being created for, so
   * mux_get() can later tell it apart from a recycled fd. */
  s->gen = axil_generation(fd);
  corm_put(mux_map, &(uint32_t){(uint32_t)fd}, s);
  return mux_get(fd);
}

static void
mux_del(socket_t fd)
{
  if (!mux_map)
    return;
  corm_del(mux_map, &(uint32_t){(uint32_t)fd});
}

/* Helpers */

#ifndef _WIN32
/* server-user password entry */
static struct passwd mux_pw;

static void
axil_tty_pw_copy(struct passwd *target, struct passwd *origin)
{
  *target = *origin;
  target->pw_name  = strdup(origin->pw_name);
  target->pw_shell = strdup(origin->pw_shell);
  target->pw_dir   = strdup(origin->pw_dir);
  target->pw_passwd = NULL;
}
#endif

static void
mux_init(void)
{
  if (mux_map)
    return;
  mux_state_type = corm_reg(sizeof(struct mux_state));
  mux_wsz_type   = corm_reg(sizeof(struct mux_wsz));
  mux_map     = corm_open(NULL, NULL, CM_U32, mux_state_type, 0xFF, 0);
  mux_pty_map = corm_open(NULL, NULL, CM_U32, CM_U32,         0xFF, 0);
  mux_wsz_map = corm_open(NULL, NULL, CM_U32, mux_wsz_type,   0xFF, 0);

#ifndef _WIN32
  if (!mux_pw.pw_name) {
    char euname[BUFSIZ] = "root";
    struct passwd *pw = getpwuid(geteuid());
    if (pw) {
      strncpy(euname, pw->pw_name, sizeof(euname) - 1);
      euname[sizeof(euname) - 1] = '\0';
    }
    pw = getpwnam(euname);
    if (pw)
      axil_tty_pw_copy(&mux_pw, pw);
    /* else: no entry to copy (a chroot without /etc/passwd, F9). mux_pw stays
     * empty and nothing below may dereference it. */
  }
#endif
}

#ifndef _WIN32
/* Who may have a terminal, resolved fresh for every request.
 *
 * Deliberately NOT axil_get_pw(): that call substitutes the server's own entry
 * for any unauthenticated descriptor, and three places below used to treat that
 * substitution as the caller's identity. Here an unauthenticated descriptor, a
 * -A-published identity, and a name with no passwd entry all resolve to NULL:
 * no identity, no terminal.
 *
 * The returned pointer is getpwnam()'s static storage. Use it before anything
 * else can call getpwnam(), i.e. immediately, in this call stack. */
static struct passwd *
tty_identity(socket_t fd)
{
  char user[BUFSIZ] = "";

  if (!FD_VALID(fd))                       /* axil_flags() does not check */
    return NULL;
  if (axil_env_get(fd, user, sizeof(user), "REMOTE_USER") != 0 || !*user)
    return NULL;          /* nobody authenticated */
  return getpwnam(user);    /* NULL for a non-account: refuse */
}

/* Deny-list on purpose: the failure that must never happen is a no-shell
 * account treated as shellable, so only known no-op shells refuse and anything
 * unrecognised still counts as a real shell. */
static int
tty_no_shell(const char *shell)
{
  return !shell || !*shell
      || !strcmp(shell, "false")        || !strcmp(shell, "nologin")
      || !strcmp(shell, "/bin/false")   || !strcmp(shell, "/usr/bin/false")
      || !strcmp(shell, "/sbin/nologin") || !strcmp(shell, "/usr/sbin/nologin");
}
#endif

/* Refuse and close: one log line, one client line, no PTY, no fork. The client
 * text travels as a WebSocket frame (axil_write frames for WS fds), so even a
 * browser sees why before the close. */
static void
tty_refuse(socket_t fd, const char *log_why, const char *msg)
{
  WARN("tty: terminal refused on %lld: %s\n", (long long)fd, log_why);
  axil_write(fd, (void *)msg, strlen(msg));
  axil_close(fd);
}

/* The line-discipline policy every PTY we create starts from, and the single
 * place that states it: the three creation sites used to each repeat a
 * different subset of these flags, and mux_ensure() never touched c_oflag at
 * all, so a guest reached that way got bare LFs.
 *
 * ECHO is deliberately left at the OS default (on), because the line discipline
 * is this session's only echo owner. That is what a real terminal is: the
 * driver echoes a byte as it arrives, which is why typing feels instant, while
 * the line itself stays buffered in the kernel until Enter. The client is
 * therefore told IAC WILL ECHO -- "I will echo, you will not" -- and stays a
 * pipe. It also has to stay that way for the whole session, so nothing here
 * clears ECHO and no code renegotiates it later: readline only echoes at all
 * when it inherits ECHO on, and a program that clears ECHO (vim) is about to
 * render the line itself. Two echoers is the one outcome nobody can recover
 * from, so there is never a second one.
 *
 * ECHOCTL is cleared, and that is the one c_lflag flag we set. Browsers send
 * DEL (0x7F) for Backspace and 0x7F is the Linux default erase character, so
 * n_tty.c:eraser() takes its iscntrl() branch and echoes BS DEL BS -- a literal
 * DEL on the wire, which is not something a terminal can render and which the
 * browser's parser reports as a parse error. With ECHOCTL off the same keypress
 * echoes BS SP BS, the sequence every terminal expects. */
#ifndef _WIN32
static void
mux_pty_termios(socket_t pty, struct termios *t)
{
  tcgetattr(pty, t);
  t->c_iflag |= ICRNL;
  t->c_iflag &= ~(IGNCR | INLCR);
  t->c_oflag |= OPOST | ONLCR;
  t->c_oflag &= ~OCRNL;
  t->c_lflag &= ~ECHOCTL;
}

static struct mux_state *
mux_ensure(socket_t fd)
{
  mux_init();
  struct mux_state *s = mux_get(fd);
  if (s && s->pty >= 0)
    return s;

  struct mux_state new_s;
  if (s) {
    memcpy(&new_s, s, sizeof(new_s));
  } else {
    memset(&new_s, 0, sizeof(new_s));
    new_s.pty = -1;
    new_s.pid = -1;
    /* Undeclared, not the memset's 0: nothing has been said to this client yet,
     * and a state that claims ECHO_CLIENT would suppress a later
     * mux_state_echo(..., ECHO_CLIENT) as a no-change. */
    new_s.echo_owner = ECHO_UNDECLARED;
  }

  if (new_s.pty < 0) {
    new_s.pty = posix_openpt(O_RDWR | O_NOCTTY);
    if (new_s.pty == -1)
      return NULL;
    if (grantpt(new_s.pty) != 0 || unlockpt(new_s.pty) != 0) {
      close(new_s.pty);
      return NULL;
    }
    mux_pty_termios(new_s.pty, &new_s.tty);
    tcsetattr(new_s.pty, TCSANOW, &new_s.tty);
  }

  return mux_put(fd, &new_s);
}

#if !AXIL_TTY_IOS
static struct passwd *
drop_priviledges(const struct passwd *pw)
{
  uid_t euid = geteuid();

  if (!pw || !pw->pw_name || !*pw->pw_name) {
    WARN("tty: no passwd identity to drop to; refusing child\n");
    return NULL;
  }

  if (euid != 0) {
    if (euid != pw->pw_uid) {
      WARN("tty: non-root server (uid %u) refusing shell for %s (uid %u)\n",
           (unsigned)euid, pw->pw_name, (unsigned)pw->pw_uid);
      return NULL;
    }
    return (struct passwd *)pw;
  }

  if (!axil_config.chroot) {
    WARN("NOT_CHROOTED - running with %s\n", pw->pw_name);
    return (struct passwd *)pw;
  }

  CBUG(setgroups(0, NULL), "setgroups\n");
  CBUG(initgroups(pw->pw_name, pw->pw_gid), "initgroups\n");
  CBUG(setgid(pw->pw_gid), "setgid\n");
  CBUG(setuid(pw->pw_uid), "setuid\n");

  return (struct passwd *)pw;
}

static int
mux_ensure_pty(socket_t cfd, struct mux_state *s)
{
  if (s->pty > 0) {
    axil_fd_unwatch(s->pty);
    if (mux_pty_map)
      corm_del(mux_pty_map, &(uint32_t){(uint32_t)s->pty});
    close(s->pty);
    s->pty = -1;
  }

  s->pty = posix_openpt(O_RDWR | O_NOCTTY);
  if (s->pty == -1)
    return -1;
  if (grantpt(s->pty) || unlockpt(s->pty)) {
    close(s->pty);
    s->pty = -1;
    return -1;
  }

  fcntl(s->pty, F_SETFL, O_NONBLOCK);

  mux_pty_termios(s->pty, &s->tty);
  tcsetattr(s->pty, TCSANOW, &s->tty);

  if (!mux_pty_map)
    mux_init();
  corm_put(mux_pty_map, &(uint32_t){(uint32_t)s->pty},
      &(uint32_t){(uint32_t)cfd});
  axil_fd_watch(s->pty);
  return 0;
}
#endif

/* PTY fork */

static inline int
command_pty(socket_t cfd, struct winsize *ws, char * const args[],
    const struct passwd *id)
{
#if AXIL_TTY_IOS
  (void)cfd;
  (void)ws;
  (void)args;
  (void)id;
  WARN("command_pty: PTY process spawning is unavailable on iOS\n");
  errno = ENOSYS;
  return -1;
#else
  /* Defence in depth: the gate in axil_tty_exec() guarantees an identity, but
   * a future caller that skips it must still fail closed rather than fork. No
   * abort: killing the server over a refused socket would be a remote DoS. */
  if (!id || !id->pw_name || !*id->pw_name) {
    WARN("command_pty: refused on %d: no passwd identity\n", cfd);
    return -1;
  }

  struct mux_state *s = mux_get(cfd);
  CBUG(!s, "command_pty: no mux state for fd %d\n", cfd);
  WARN("command_pty: called for cfd=%d args[0]=%s\n", cfd, args[0] ? args[0] : "(null)");

  if (mux_ensure_pty(cfd, s) < 0)
    return -1;

  /* State the echo policy here, where the echoer is actually born: a PTY has
   * just been created and its line discipline is about to be the sole owner of
   * echoing. It used to be stated from on_axil_connect instead, which only runs
   * for our own GET:/tty route -- so a socket owned by another module (nd puts
   * its game and its shell on one /nd socket) got a PTY with nobody having said
   * WILL ECHO, and the client had been told nothing or worse. ECHO is a property
   * of the PTY, not of the route that happens to own the socket, so it belongs
   * on this path. Guarded on the owner rather than on "have we said it", because
   * a second command on a socket whose PTY died and was replaced has to say it
   * again, and one that replaced a live PTY must not. */
  mux_state_echo(cfd, s, ECHO_PTY);

  pid_t p = fork();
  if (p == 0) { /* child */
    axil_fork_child_reset();

    /* Copy the identity onto the stack before anything else can disturb
     * getpwnam()'s static storage. The gate already refused a no-shell login
     * shell, so reaching here with an empty shell means an explicit program,
     * which is not a shell and stays reachable. */
    char id_shell[BUFSIZ], id_dir[BUFSIZ], id_name[BUFSIZ];
    snprintf(id_shell, sizeof(id_shell), "%s", id->pw_shell ? id->pw_shell : "");
    snprintf(id_dir, sizeof(id_dir), "%s", id->pw_dir ? id->pw_dir : "/tmp");
    snprintf(id_name, sizeof(id_name), "%s", id->pw_name ? id->pw_name : "user");

    (void)setsid();

    int slave_fd = open(ptsname(s->pty), O_RDWR);
    if (slave_fd == -1)
      _exit(1);

    const struct passwd *pw = drop_priviledges(id);
    if (!pw)
      _exit(1);

    close(s->pty);

    (void)ioctl(slave_fd, TIOCSCTTY, 0);
    if (ws && (ws->ws_row > 0 || ws->ws_col > 0))
      (void)ioctl(slave_fd, TIOCSWINSZ, ws);

    dup2(slave_fd, STDIN_FILENO);
    dup2(slave_fd, STDOUT_FILENO);
    dup2(slave_fd, STDERR_FILENO);
    if (slave_fd > 2)
      close(slave_fd);

    /* The shell field was vetted by the gate; a login shell here is real by
     * construction. An explicit program never consults it. There is no
     * fallback left: a login shell with an empty shell cannot reach this
     * point, and the child exits rather than execing /bin/sh. */
    if ((!args || !args[0]) && !*id_shell)
      _exit(1);
    char *alt_args[] = { id_shell, NULL };
    char * const *real_args = (args && args[0]) ? args : alt_args;
    char home[BUFSIZ + 16], user[BUFSIZ + 16], shell[BUFSIZ + 16];
    snprintf(home,  sizeof(home),  "HOME=%s",  id_dir);
    snprintf(user,  sizeof(user),  "USER=%s",  id_name);
    snprintf(shell, sizeof(shell), "SHELL=%s", (args && args[0]) ? args[0] : id_shell);

    char * const env[] = {
#ifdef __APPLE__
      /* /opt/homebrew is the arm64 Homebrew prefix; /usr/local is Intel's.
       * Entries that do not exist are ignored, so this stays correct on a
       * non-Homebrew macOS. dyld reads DYLD_LIBRARY_PATH, and SIP strips it
       * for SIP-protected binaries (/bin/sh, /usr/bin/man), so it is only
       * best-effort and is inherited by the shell's non-protected children. */
      "PATH=/opt/homebrew/bin:/opt/homebrew/sbin:/usr/bin:/bin:/usr/sbin:"
        "/sbin:/usr/local/bin",
      "DYLD_LIBRARY_PATH=/usr/local/lib:/opt/homebrew/lib",
#else
      "PATH=/bin:/usr/bin:/usr/local/bin",
      "LD_LIBRARY_PATH=/lib:/usr/lib:/usr/local/lib",
#endif
      "TERM=xterm-256color",
      "COLORTERM=truecolor",
      home, user, shell,
      NULL,
    };

    /* execvpe(3) is a glibc extension (POSIX.1-2008 TC1, but never implemented
     * on Darwin) and its implicit declaration is a hard error on clang >= 15,
     * which is what broke the arm64 brew build. Both of these are plain POSIX.
     * argv[0] is expected to be a full path, as it is everywhere else in axil
     * (see axil_posix popen2), so execve() carries our curated environment;
     * execvp() stays as the fallback for a bare name. */
    execve(real_args[0], real_args, env);
    execvp(real_args[0], real_args);
    _exit(127);
  }

  return p;
#endif
}

/* ------------------------------------------------------------------ */
/* Jailed privsep PTY spawner worker (POSIX, !iOS)                     */
/* ------------------------------------------------------------------ */

#if !AXIL_TTY_IOS

#define TTY_PRIV_MAX_CHILDREN 256

enum tty_priv_op {
  TTY_PRIV_SHELL = 1,
  TTY_PRIV_MAN   = 2,
  TTY_PRIV_KILL  = 3,
};

struct tty_priv_req {
  uint32_t op;
  uint32_t man_by_path;
  int32_t  child_pid;
  uint16_t ws_row;
  uint16_t ws_col;
  char     username[64];
  char     ticket[TTY_TICKET_MAX_LEN];
  char     man_arg[256];
};

struct tty_priv_rep {
  int32_t  status;
  int32_t  child_pid;
  uint32_t has_fd;
  char     reason[128];
};

static int   tty_priv_fd = -1;
static pid_t tty_worker_pid = -1;

static pid_t tty_tracked_children[TTY_PRIV_MAX_CHILDREN];
static volatile sig_atomic_t tty_worker_sigchld = 0;

static void
tty_worker_on_sigchld(int sig)
{
  (void)sig;
  tty_worker_sigchld = 1;
}

static void
tty_worker_track_add(pid_t pid)
{
  if (pid <= 1)
    return;
  for (size_t i = 0; i < TTY_PRIV_MAX_CHILDREN; i++) {
    if (tty_tracked_children[i] == 0) {
      tty_tracked_children[i] = pid;
      return;
    }
  }
}

static int
tty_worker_track_has(pid_t pid)
{
  if (pid <= 1)
    return 0;
  for (size_t i = 0; i < TTY_PRIV_MAX_CHILDREN; i++) {
    if (tty_tracked_children[i] == pid)
      return 1;
  }
  return 0;
}

static void
tty_worker_track_remove(pid_t pid)
{
  if (pid <= 1)
    return;
  for (size_t i = 0; i < TTY_PRIV_MAX_CHILDREN; i++) {
    if (tty_tracked_children[i] == pid)
      tty_tracked_children[i] = 0;
  }
}

static void
tty_worker_reap(void)
{
  tty_worker_sigchld = 0;
  int st = 0;
  pid_t p;
  while ((p = waitpid(-1, &st, WNOHANG)) > 0)
    tty_worker_track_remove(p);
}

static void
tty_worker_kill_all(void)
{
  for (size_t i = 0; i < TTY_PRIV_MAX_CHILDREN; i++) {
    pid_t pid = tty_tracked_children[i];
    if (pid > 1) {
      (void)kill(-pid, SIGKILL);
      (void)kill(pid, SIGKILL);
      tty_tracked_children[i] = 0;
    }
  }
  tty_worker_reap();
}

static int
tty_priv_user_in_priv_group(const char *username, gid_t primary_gid)
{
  static const char *const deny[] = {
    "root", "wheel", "sudo", "adm", "shadow", "staff", "operator",
    "daemon", "bin", "sys", "disk", "kmem", "docker", "lxd", "libvirt",
    NULL
  };
  if (!username || !*username)
    return 1;
  for (int i = 0; deny[i]; i++) {
    struct group *gr = getgrnam(deny[i]);
    if (!gr)
      continue;
    if (gr->gr_gid == primary_gid)
      return 1;
    if (gr->gr_mem) {
      for (char **m = gr->gr_mem; *m; m++) {
        if (strcmp(*m, username) == 0)
          return 1;
      }
    }
  }
  return 0;
}

int
tty_privsep_policy_check_pw(const struct passwd *pw, int ticket_uid,
                            uid_t www_uid, char *reason, size_t reason_len)
{
  if (reason && reason_len > 0)
    reason[0] = '\0';

  if (!pw || !pw->pw_name || !pw->pw_name[0]) {
    if (reason && reason_len > 0)
      snprintf(reason, reason_len, "no passwd identity");
    return -1;
  }
  if (ticket_uid < 0 || (uid_t)ticket_uid != pw->pw_uid) {
    if (reason && reason_len > 0)
      snprintf(reason, reason_len, "ticket uid mismatch");
    return -1;
  }
  if (pw->pw_uid == 0 || pw->pw_gid == 0) {
    if (reason && reason_len > 0)
      snprintf(reason, reason_len, "root uid/gid forbidden");
    return -1;
  }
  if (pw->pw_uid < 1000) {
    if (reason && reason_len > 0)
      snprintf(reason, reason_len, "system uid forbidden");
    return -1;
  }
  if (pw->pw_uid == www_uid) {
    if (reason && reason_len > 0)
      snprintf(reason, reason_len, "server uid forbidden");
    return -1;
  }
  if (tty_no_shell(pw->pw_shell) || pw->pw_shell[0] != '/') {
    if (reason && reason_len > 0)
      snprintf(reason, reason_len, "account has no valid login shell");
    return -1;
  }
  if (tty_priv_user_in_priv_group(pw->pw_name, pw->pw_gid)) {
    if (reason && reason_len > 0)
      snprintf(reason, reason_len, "privileged group membership forbidden");
    return -1;
  }
  return 0;
}

int
tty_privsep_validate_man_arg(const char *arg, int by_path)
{
  if (!arg || !*arg)
    return -1;
  size_t len = strlen(arg);
  if (len >= 256)
    return -1;
  if (arg[0] == '-')
    return -1;
  if (strstr(arg, "..") != NULL)
    return -1;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)arg[i];
    int ok = (c >= 'a' && c <= 'z')
          || (c >= 'A' && c <= 'Z')
          || (c >= '0' && c <= '9')
          || c == '.' || c == '_' || c == '-'
          || (by_path && c == '/');
    if (!ok)
      return -1;
  }
  if (by_path) {
    if (len <= 3 || strcmp(arg + len - 3, ".10") != 0)
      return -1;
    if (arg[len - 4] == '/')
      return -1;
  }
  return 0;
}

static int
tty_priv_write_full(int fd, const void *buf, size_t n)
{
  const unsigned char *p = (const unsigned char *)buf;
  size_t sent = 0;
  while (sent < n) {
#ifdef MSG_NOSIGNAL
    ssize_t w = send(fd, p + sent, n - sent, MSG_NOSIGNAL);
#else
    ssize_t w = write(fd, p + sent, n - sent);
#endif
    if (w < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (w == 0)
      return -1;
    sent += (size_t)w;
  }
  return 0;
}

static int
tty_priv_read_full(int fd, void *buf, size_t n, int reap_on_eintr)
{
  unsigned char *p = (unsigned char *)buf;
  size_t got = 0;
  while (got < n) {
    if (reap_on_eintr && tty_worker_sigchld)
      tty_worker_reap();
    ssize_t r = read(fd, p + got, n - got);
    if (r < 0) {
      if (errno == EINTR) {
        if (reap_on_eintr)
          tty_worker_reap();
        continue;
      }
      return -1;
    }
    if (r == 0)
      return -1;
    got += (size_t)r;
  }
  return 0;
}

static int
tty_priv_send_rep(int sock_fd, const struct tty_priv_rep *rep, int pass_fd)
{
  struct iovec iov;
  iov.iov_base = (void *)rep;
  iov.iov_len  = sizeof(*rep);

  struct msghdr msg;
  memset(&msg, 0, sizeof(msg));
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;

  union {
    struct cmsghdr align;
    unsigned char  buf[CMSG_SPACE(sizeof(int))];
  } ctrl;

  if (pass_fd >= 0) {
    memset(&ctrl, 0, sizeof(ctrl));
    msg.msg_control = ctrl.buf;
    msg.msg_controllen = sizeof(ctrl.buf);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type  = SCM_RIGHTS;
    cmsg->cmsg_len   = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &pass_fd, sizeof(int));
  }

  int flags = 0;
#ifdef MSG_NOSIGNAL
  flags |= MSG_NOSIGNAL;
#endif

  ssize_t n;
  do {
    n = sendmsg(sock_fd, &msg, flags);
  } while (n < 0 && errno == EINTR);
  if (n < 0)
    return -1;
  if ((size_t)n < sizeof(*rep)) {
    return tty_priv_write_full(sock_fd,
        (const unsigned char *)rep + n, sizeof(*rep) - (size_t)n);
  }
  return 0;
}

static int
tty_priv_recv_rep(int sock_fd, struct tty_priv_rep *rep, int *fd_out)
{
  if (fd_out)
    *fd_out = -1;

  unsigned char *p = (unsigned char *)rep;
  size_t got = 0;
  int received_fd = -1;

  while (got < sizeof(*rep)) {
    struct iovec iov;
    iov.iov_base = p + got;
    iov.iov_len  = sizeof(*rep) - got;

    union {
      struct cmsghdr align;
      unsigned char  buf[CMSG_SPACE(sizeof(int) * 4)];
    } ctrl;
    memset(&ctrl, 0, sizeof(ctrl));

    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.buf;
    msg.msg_controllen = sizeof(ctrl.buf);

    int flags = 0;
#ifdef MSG_CMSG_CLOEXEC
    flags |= MSG_CMSG_CLOEXEC;
#endif

    ssize_t r;
    do {
      r = recvmsg(sock_fd, &msg, flags);
    } while (r < 0 && errno == EINTR);
    if (r <= 0) {
      if (received_fd >= 0)
        close(received_fd);
      return -1;
    }

    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
         cmsg != NULL;
         cmsg = CMSG_NXTHDR(&msg, cmsg)) {
      if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
        size_t data_len = (size_t)(cmsg->cmsg_len - CMSG_LEN(0));
        size_t nfds = data_len / sizeof(int);
        int fds[4];
        if (nfds > 4) nfds = 4;
        memcpy(fds, CMSG_DATA(cmsg), nfds * sizeof(int));
        for (size_t i = 0; i < nfds; i++) {
          if (received_fd < 0 && fds[i] >= 0) {
            received_fd = fds[i];
            fcntl(received_fd, F_SETFD, FD_CLOEXEC);
          } else if (fds[i] >= 0) {
            close(fds[i]);
          }
        }
      }
    }

    got += (size_t)r;
  }

  if (fd_out) {
    *fd_out = received_fd;
  } else if (received_fd >= 0) {
    close(received_fd);
  }
  return 0;
}

static void
tty_child_scrub_fds(void)
{
  long max_fd = sysconf(_SC_OPEN_MAX);
  if (max_fd < 0 || max_fd > 4096)
    max_fd = 1024;
  for (int fd = 3; fd < (int)max_fd; fd++)
    close(fd);
}

static void
tty_worker_handle_shell(int sock_fd, unsigned char worker_key[32],
                        uid_t www_uid, const struct tty_priv_req *req,
                        struct tty_priv_rep *rep)
{
  rep->status = -1;
  rep->child_pid = -1;
  rep->has_fd = 0;

  int ticket_uid = -1;
  if (!tty_ticket_verify_internal(worker_key, req->username, req->ticket, &ticket_uid)) {
    snprintf(rep->reason, sizeof(rep->reason), "invalid or expired ticket");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }

  struct passwd *pw = getpwnam(req->username);
  if (!pw) {
    snprintf(rep->reason, sizeof(rep->reason), "unknown passwd user");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }

  char name_buf[64], shell_buf[256], dir_buf[256];
  struct passwd pw_copy = *pw;
  snprintf(name_buf,  sizeof(name_buf),  "%s", pw->pw_name  ? pw->pw_name  : "");
  snprintf(shell_buf, sizeof(shell_buf), "%s", pw->pw_shell ? pw->pw_shell : "");
  snprintf(dir_buf,   sizeof(dir_buf),   "%s", pw->pw_dir   ? pw->pw_dir   : "/tmp");
  pw_copy.pw_name  = name_buf;
  pw_copy.pw_shell = shell_buf;
  pw_copy.pw_dir   = dir_buf;

  if (tty_privsep_policy_check_pw(&pw_copy, ticket_uid, www_uid,
                                  rep->reason, sizeof(rep->reason)) != 0) {
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }

  int master = posix_openpt(O_RDWR | O_NOCTTY);
  if (master < 0) {
    snprintf(rep->reason, sizeof(rep->reason), "posix_openpt failed");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }
  if (grantpt(master) != 0 || unlockpt(master) != 0) {
    close(master);
    snprintf(rep->reason, sizeof(rep->reason), "grantpt/unlockpt failed");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }
  const char *sp = ptsname(master);
  if (!sp || !*sp) {
    close(master);
    snprintf(rep->reason, sizeof(rep->reason), "ptsname failed");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }
  char slave_path[128];
  snprintf(slave_path, sizeof(slave_path), "%s", sp);

  struct termios t;
  mux_pty_termios(master, &t);
  tcsetattr(master, TCSANOW, &t);

  struct winsize ws;
  memset(&ws, 0, sizeof(ws));
  ws.ws_row = req->ws_row;
  ws.ws_col = req->ws_col;
  if (ws.ws_row > 0 || ws.ws_col > 0)
    (void)ioctl(master, TIOCSWINSZ, &ws);

  int slave = open(slave_path, O_RDWR | O_NOCTTY);
  if (slave < 0) {
    close(master);
    snprintf(rep->reason, sizeof(rep->reason), "open slave pty failed");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }
  if (geteuid() == 0) {
    if (fchown(slave, pw_copy.pw_uid, pw_copy.pw_gid) != 0 ||
        fchmod(slave, 0600) != 0) {
      close(slave);
      close(master);
      snprintf(rep->reason, sizeof(rep->reason), "fchown/fchmod slave failed");
      (void)tty_priv_send_rep(sock_fd, rep, -1);
      return;
    }
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(slave);
    close(master);
    snprintf(rep->reason, sizeof(rep->reason), "fork failed");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }

  if (pid == 0) {
    axil_fork_child_reset();
    tty_memzero(worker_key, 32);

    signal(SIGCHLD, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT,  SIG_DFL);

    (void)setsid();
    (void)ioctl(slave, TIOCSCTTY, 0);
    if (ws.ws_row > 0 || ws.ws_col > 0)
      (void)ioctl(slave, TIOCSWINSZ, &ws);

    if (geteuid() == 0) {
      if (setgroups(0, NULL) != 0)
        _exit(1);
      if (initgroups(pw_copy.pw_name, pw_copy.pw_gid) != 0) {
        gid_t g = pw_copy.pw_gid;
        if (setgroups(1, &g) != 0)
          _exit(1);
      }
      if (setgid(pw_copy.pw_gid) != 0)
        _exit(1);
      if (setuid(pw_copy.pw_uid) != 0)
        _exit(1);
      if (setuid(0) == 0 || geteuid() == 0)
        _exit(1);
    } else if (geteuid() != pw_copy.pw_uid) {
      _exit(1);
    }

    if (dup2(slave, STDIN_FILENO) < 0 ||
        dup2(slave, STDOUT_FILENO) < 0 ||
        dup2(slave, STDERR_FILENO) < 0)
      _exit(1);
    tty_child_scrub_fds();

    if (pw_copy.pw_dir[0]) {
      if (chdir(pw_copy.pw_dir) != 0) { /* stay in current dir if missing */ }
    }

    char *argv_sh[] = { pw_copy.pw_shell, NULL };
    char home[300], user[96], shell[300];
    snprintf(home,  sizeof(home),  "HOME=%s",  pw_copy.pw_dir);
    snprintf(user,  sizeof(user),  "USER=%s",  pw_copy.pw_name);
    snprintf(shell, sizeof(shell), "SHELL=%s", pw_copy.pw_shell);

    char *const env[] = {
#ifdef __APPLE__
      "PATH=/opt/homebrew/bin:/opt/homebrew/sbin:/usr/bin:/bin:/usr/sbin:/sbin:/usr/local/bin",
      "DYLD_LIBRARY_PATH=/usr/local/lib:/opt/homebrew/lib",
#else
      "PATH=/bin:/usr/bin:/usr/local/bin",
      "LD_LIBRARY_PATH=/lib:/usr/lib:/usr/local/lib",
#endif
      "TERM=xterm-256color",
      "COLORTERM=truecolor",
      home, user, shell,
      NULL
    };

    execve(pw_copy.pw_shell, argv_sh, env);
    _exit(127);
  }

  close(slave);
  tty_worker_track_add(pid);

  rep->status = 0;
  rep->child_pid = (int32_t)pid;
  rep->has_fd = 1;
  (void)tty_priv_send_rep(sock_fd, rep, master);
  close(master);
}

static void
tty_worker_handle_man(int sock_fd, unsigned char worker_key[32],
                      uid_t www_uid, gid_t www_gid,
                      const struct tty_priv_req *req,
                      struct tty_priv_rep *rep)
{
  rep->status = -1;
  rep->child_pid = -1;
  rep->has_fd = 0;

  if (tty_privsep_validate_man_arg(req->man_arg, req->man_by_path != 0) != 0) {
    snprintf(rep->reason, sizeof(rep->reason), "invalid man argument");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }

  int master = posix_openpt(O_RDWR | O_NOCTTY);
  if (master < 0) {
    snprintf(rep->reason, sizeof(rep->reason), "posix_openpt failed");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }
  if (grantpt(master) != 0 || unlockpt(master) != 0) {
    close(master);
    snprintf(rep->reason, sizeof(rep->reason), "grantpt/unlockpt failed");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }
  const char *sp = ptsname(master);
  if (!sp || !*sp) {
    close(master);
    snprintf(rep->reason, sizeof(rep->reason), "ptsname failed");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }
  char slave_path[128];
  snprintf(slave_path, sizeof(slave_path), "%s", sp);

  struct termios t;
  mux_pty_termios(master, &t);
  tcsetattr(master, TCSANOW, &t);

  struct winsize ws;
  memset(&ws, 0, sizeof(ws));
  ws.ws_row = req->ws_row;
  ws.ws_col = req->ws_col;
  if (ws.ws_row > 0 || ws.ws_col > 0)
    (void)ioctl(master, TIOCSWINSZ, &ws);

  int slave = open(slave_path, O_RDWR | O_NOCTTY);
  if (slave < 0) {
    close(master);
    snprintf(rep->reason, sizeof(rep->reason), "open slave pty failed");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }
  if (geteuid() == 0) {
    if (fchown(slave, www_uid, www_gid) != 0 || fchmod(slave, 0600) != 0) {
      close(slave);
      close(master);
      snprintf(rep->reason, sizeof(rep->reason), "fchown/fchmod slave failed");
      (void)tty_priv_send_rep(sock_fd, rep, -1);
      return;
    }
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(slave);
    close(master);
    snprintf(rep->reason, sizeof(rep->reason), "fork failed");
    (void)tty_priv_send_rep(sock_fd, rep, -1);
    return;
  }

  if (pid == 0) {
    axil_fork_child_reset();
    tty_memzero(worker_key, 32);

    signal(SIGCHLD, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT,  SIG_DFL);

    (void)setsid();
    (void)ioctl(slave, TIOCSCTTY, 0);
    if (ws.ws_row > 0 || ws.ws_col > 0)
      (void)ioctl(slave, TIOCSWINSZ, &ws);

    /* man NEVER runs as root or as a shell user — always as _www. */
    if (geteuid() == 0) {
      if (www_uid == 0 || www_gid == 0)
        _exit(1);
      if (setgroups(1, &www_gid) != 0)
        _exit(1);
      if (setgid(www_gid) != 0)
        _exit(1);
      if (setuid(www_uid) != 0)
        _exit(1);
      if (setuid(0) == 0 || geteuid() == 0)
        _exit(1);
    }

    if (dup2(slave, STDIN_FILENO) < 0 ||
        dup2(slave, STDOUT_FILENO) < 0 ||
        dup2(slave, STDERR_FILENO) < 0)
      _exit(1);
    tty_child_scrub_fds();

    char man_arg_copy[256];
    snprintf(man_arg_copy, sizeof(man_arg_copy), "%s", req->man_arg);

    char *argv_path[]  = { "/usr/bin/man", "-P", "cat", "-l", man_arg_copy, NULL };
    char *argv_topic[] = { "/usr/bin/man", "-P", "cat", "-s", "10", man_arg_copy, NULL };
    char *const env[] = {
      "PATH=/bin:/usr/bin:/usr/local/bin",
      "TERM=xterm-256color",
      "COLORTERM=truecolor",
      "MANPAGER=cat",
      "PAGER=cat",
      "HOME=/tmp",
      "USER=_www",
      NULL
    };

    execve("/usr/bin/man", req->man_by_path ? argv_path : argv_topic, env);
    _exit(127);
  }

  close(slave);
  tty_worker_track_add(pid);

  rep->status = 0;
  rep->child_pid = (int32_t)pid;
  rep->has_fd = 1;
  (void)tty_priv_send_rep(sock_fd, rep, master);
  close(master);
}

static void
tty_worker_handle_kill(int sock_fd, const struct tty_priv_req *req,
                       struct tty_priv_rep *rep)
{
  rep->status = 0;
  rep->child_pid = req->child_pid;
  rep->has_fd = 0;

  pid_t pid = (pid_t)req->child_pid;
  /* Never kill(-1, SIGKILL) or kill arbitrary untracked PIDs. */
  if (pid > 1 && tty_worker_track_has(pid)) {
    (void)kill(-pid, SIGKILL);
    (void)kill(pid, SIGKILL);
    tty_worker_track_remove(pid);
    tty_worker_reap();
  }
  (void)tty_priv_send_rep(sock_fd, rep, -1);
}

static void
tty_priv_worker_loop(int sock_fd, unsigned char worker_key[32],
                     uid_t www_uid, gid_t www_gid)
{
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = tty_worker_on_sigchld;
  sa.sa_flags = SA_NOCLDSTOP;
  sigaction(SIGCHLD, &sa, NULL);
  signal(SIGPIPE, SIG_IGN);

  for (;;) {
    struct tty_priv_req req;
    struct tty_priv_rep rep;
    memset(&req, 0, sizeof(req));
    memset(&rep, 0, sizeof(rep));

    if (tty_priv_read_full(sock_fd, &req, sizeof(req), 1) != 0)
      break;

    tty_worker_reap();

    /* Always NUL-terminate untrusted IPC string buffers. */
    req.username[sizeof(req.username) - 1] = '\0';
    req.ticket[sizeof(req.ticket) - 1]     = '\0';
    req.man_arg[sizeof(req.man_arg) - 1]   = '\0';

    switch ((enum tty_priv_op)req.op) {
    case TTY_PRIV_SHELL:
      tty_worker_handle_shell(sock_fd, worker_key, www_uid, &req, &rep);
      break;
    case TTY_PRIV_MAN:
      tty_worker_handle_man(sock_fd, worker_key, www_uid, www_gid, &req, &rep);
      break;
    case TTY_PRIV_KILL:
      tty_worker_handle_kill(sock_fd, &req, &rep);
      break;
    default:
      rep.status = -1;
      rep.child_pid = -1;
      snprintf(rep.reason, sizeof(rep.reason), "unknown privsep opcode");
      (void)tty_priv_send_rep(sock_fd, &rep, -1);
      break;
    }

    tty_memzero(&req, sizeof(req));
  }

  tty_worker_kill_all();
}

int
tty_privsep_start_with_key(const unsigned char key[32],
                           uid_t www_uid, gid_t www_gid)
{
  if (!key)
    return -1;
  if (tty_priv_fd >= 0)
    tty_privsep_stop();

  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
    return -1;
  fcntl(sv[0], F_SETFD, FD_CLOEXEC);
  fcntl(sv[1], F_SETFD, FD_CLOEXEC);

  pid_t pid = fork();
  if (pid < 0) {
    close(sv[0]);
    close(sv[1]);
    return -1;
  }

  if (pid == 0) {
    unsigned char worker_key[32];
    memcpy(worker_key, key, 32);

    close(sv[0]);
    tty_priv_fd = -1;
    tty_worker_pid = -1;
    memset(tty_tracked_children, 0, sizeof(tty_tracked_children));
    axil_fork_child_reset();

    tty_priv_worker_loop(sv[1], worker_key, www_uid, www_gid);

    tty_memzero(worker_key, sizeof(worker_key));
    close(sv[1]);
    _exit(0);
  }

  close(sv[1]);
  tty_priv_fd = sv[0];
  tty_worker_pid = pid;
  return 0;
}

void
tty_privsep_stop(void)
{
  if (tty_priv_fd >= 0) {
    close(tty_priv_fd);
    tty_priv_fd = -1;
  }
  if (tty_worker_pid > 1) {
    int st = 0;
    while (waitpid(tty_worker_pid, &st, 0) < 0 && errno == EINTR)
      ;
    tty_worker_pid = -1;
  }
}

static int
tty_priv_call(const struct tty_priv_req *req, struct tty_priv_rep *rep, int *fd_out)
{
  if (fd_out)
    *fd_out = -1;
  if (tty_priv_fd < 0 || !req || !rep)
    return -1;
  if (tty_priv_write_full(tty_priv_fd, req, sizeof(*req)) != 0)
    return -1;
  if (tty_priv_recv_rep(tty_priv_fd, rep, fd_out) != 0)
    return -1;
  return 0;
}

int
tty_privsep_request_shell(const char *username, const char *ticket,
                          uint16_t rows, uint16_t cols,
                          int *pty_fd_out, pid_t *pid_out,
                          char *reason, size_t reason_len)
{
  if (pty_fd_out) *pty_fd_out = -1;
  if (pid_out)    *pid_out = -1;
  if (reason && reason_len > 0) reason[0] = '\0';

  if (tty_priv_fd < 0 || !username || !*username || !ticket || !*ticket)
    return -1;

  struct tty_priv_req req;
  struct tty_priv_rep rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.op = TTY_PRIV_SHELL;
  req.ws_row = rows;
  req.ws_col = cols;
  snprintf(req.username, sizeof(req.username), "%s", username);
  snprintf(req.ticket,   sizeof(req.ticket),   "%s", ticket);

  int fd = -1;
  int rc = tty_priv_call(&req, &rep, &fd);
  tty_memzero(&req, sizeof(req));
  if (rc != 0 || rep.status != 0 || fd < 0) {
    if (fd >= 0) close(fd);
    if (reason && reason_len > 0)
      snprintf(reason, reason_len, "%s", rep.reason[0] ? rep.reason : "privsep denied");
    return -1;
  }
  if (pty_fd_out) *pty_fd_out = fd;
  else close(fd);
  if (pid_out) *pid_out = (pid_t)rep.child_pid;
  return 0;
}

int
tty_privsep_request_man(int by_path, const char *man_arg,
                        uint16_t rows, uint16_t cols,
                        int *pty_fd_out, pid_t *pid_out,
                        char *reason, size_t reason_len)
{
  if (pty_fd_out) *pty_fd_out = -1;
  if (pid_out)    *pid_out = -1;
  if (reason && reason_len > 0) reason[0] = '\0';

  if (tty_priv_fd < 0 || !man_arg || !*man_arg)
    return -1;

  struct tty_priv_req req;
  struct tty_priv_rep rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.op = TTY_PRIV_MAN;
  req.man_by_path = by_path ? 1U : 0U;
  req.ws_row = rows;
  req.ws_col = cols;
  snprintf(req.man_arg, sizeof(req.man_arg), "%s", man_arg);

  int fd = -1;
  int rc = tty_priv_call(&req, &rep, &fd);
  if (rc != 0 || rep.status != 0 || fd < 0) {
    if (fd >= 0) close(fd);
    if (reason && reason_len > 0)
      snprintf(reason, reason_len, "%s", rep.reason[0] ? rep.reason : "man denied");
    return -1;
  }
  if (pty_fd_out) *pty_fd_out = fd;
  else close(fd);
  if (pid_out) *pid_out = (pid_t)rep.child_pid;
  return 0;
}

int
tty_privsep_request_kill(pid_t child_pid)
{
  if (tty_priv_fd < 0 || child_pid <= 1)
    return -1;
  struct tty_priv_req req;
  struct tty_priv_rep rep;
  memset(&req, 0, sizeof(req));
  memset(&rep, 0, sizeof(rep));
  req.op = TTY_PRIV_KILL;
  req.child_pid = (int32_t)child_pid;
  return tty_priv_call(&req, &rep, NULL);
}

static int
tty_priv_parse_man_argv(char **argv, int *by_path_out, char *arg_out, size_t arg_len)
{
  if (!argv || !argv[0])
    return -1;
  if (strcmp(argv[0], "/usr/bin/man") != 0 && strcmp(argv[0], "man") != 0)
    return -1;

  int i = 1;
  if (argv[i] && strcmp(argv[i], "-P") == 0) {
    if (!argv[i + 1] || strcmp(argv[i + 1], "cat") != 0)
      return -1;
    i += 2;
  }
  if (!argv[i])
    return -1;

  if (strcmp(argv[i], "-l") == 0) {
    if (!argv[i + 1] || argv[i + 2] != NULL)
      return -1;
    *by_path_out = 1;
    snprintf(arg_out, arg_len, "%s", argv[i + 1]);
    return 0;
  }
  if (strcmp(argv[i], "-s") == 0) {
    if (!argv[i + 1] || strcmp(argv[i + 1], "10") != 0 ||
        !argv[i + 2] || argv[i + 3] != NULL)
      return -1;
    *by_path_out = 0;
    snprintf(arg_out, arg_len, "%s", argv[i + 2]);
    return 0;
  }
  if (strcmp(argv[i], "10") == 0 && argv[i + 1] && argv[i + 2] == NULL) {
    *by_path_out = 0;
    snprintf(arg_out, arg_len, "%s", argv[i + 1]);
    return 0;
  }
  if (argv[i + 1] == NULL) {
    *by_path_out = 0;
    snprintf(arg_out, arg_len, "%s", argv[i]);
    return 0;
  }
  return -1;
}

static struct mux_state *
mux_ensure_state_only(socket_t fd)
{
  mux_init();
  struct mux_state *s = mux_get(fd);
  if (s)
    return s;
  struct mux_state new_s;
  memset(&new_s, 0, sizeof(new_s));
  new_s.pty = -1;
  new_s.pid = -1;
  new_s.echo_owner = ECHO_UNDECLARED;
  return mux_put(fd, &new_s);
}

#endif /* !AXIL_TTY_IOS */

#endif /* !_WIN32 */

XY_IMPL(int, axil_tty_exec,
    socket_t, fd,
    char **, argv)
{
#ifdef _WIN32
  (void)argv;
  tty_refuse(fd, "unsupported on Windows",
      "Terminal disabled: unsupported on Windows.\n");
  errno = ENOSYS;
  return -1;
#else
  /* The single choke point: command_pty() has exactly one caller, and the NAWS
   * auto-spawn funnels through axil_tty_shell() below. Refusing here allocates
   * no PTY (mux_ensure() opens one itself) and forks no child. A -A-published
   * identity gets its own message: the name on it is the operator's own, so
   * "no account" would be a lie and "automatic login" tells the operator
   * exactly which switch to blame. */
  if (FD_VALID(fd) && (axil_flags(fd) & DF_AUTH_AUTO) &&
      (geteuid() == 0
#if !AXIL_TTY_IOS
       || tty_priv_fd >= 0
#endif
      )) {
    tty_refuse(fd, "automatic (-A) identity",
        "Terminal disabled: automatic login.\n");
    return -1;
  }

#if !AXIL_TTY_IOS
  if (tty_priv_fd >= 0) {
    struct mux_state *s = mux_get(fd);
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    struct mux_wsz *w = mux_wsz_get(fd);
    if (w)
      ws = w->ws;
    else if (s)
      ws = s->wsz;

    int master_fd = -1;
    pid_t child_pid = -1;
    char reason[128] = {0};

    if (!argv || !argv[0]) {
      /* Login shell: require REMOTE_USER + HMAC-signed ticket from axil-auth. */
      char user[64] = {0};
      char ticket[TTY_TICKET_MAX_LEN] = {0};
      if (!FD_VALID(fd) || axil_env_get(fd, user, sizeof(user), "REMOTE_USER") != 0 || !user[0]) {
        tty_refuse(fd, "no authenticated identity",
            "Terminal disabled: no account.\n");
        return -1;
      }
      if (auth_get_tty_ticket((int)fd, ticket, sizeof(ticket)) != 1 || !ticket[0]) {
        tty_refuse(fd, "missing signed tty ticket",
            "Terminal disabled: authentication ticket required.\n");
        return -1;
      }
      int rc = tty_privsep_request_shell(user, ticket, ws.ws_row, ws.ws_col,
                                         &master_fd, &child_pid,
                                         reason, sizeof(reason));
      tty_memzero(ticket, sizeof(ticket));
      if (rc != 0) {
        WARN("tty: privsep shell refused for %s: %s\n", user, reason);
        tty_refuse(fd, reason[0] ? reason : "privsep refused",
            "Terminal disabled for this account.\n");
        return -1;
      }
    } else {
      /* Explicit command: ONLY /usr/bin/man is allowed under privsep. */
      int by_path = 0;
      char man_arg[256] = {0};
      if (tty_priv_parse_man_argv(argv, &by_path, man_arg, sizeof(man_arg)) != 0) {
        WARN("tty: privsep refused arbitrary command %s on fd %d\n", argv[0], fd);
        return -1;
      }
      if (tty_privsep_request_man(by_path, man_arg, ws.ws_row, ws.ws_col,
                                  &master_fd, &child_pid,
                                  reason, sizeof(reason)) != 0) {
        WARN("tty: privsep man refused (%s): %s\n", man_arg, reason);
        return -1;
      }
    }

    s = mux_ensure_state_only(fd);
    if (!s) {
      close(master_fd);
      tty_privsep_request_kill(child_pid);
      return -1;
    }
    if (s->pty > 0) {
      if (s->priv_child && s->pid > 1)
        tty_privsep_request_kill(s->pid);
      axil_fd_unwatch(s->pty);
      if (mux_pty_map)
        corm_del(mux_pty_map, &(uint32_t){(uint32_t)s->pty});
      close(s->pty);
      s->pty = -1;
    }

    fcntl(master_fd, F_SETFL, O_NONBLOCK);
    s->wsz = ws;
    s->pty = master_fd;
    s->pid = (int)child_pid;
    s->priv_child = 1;
    corm_put(mux_pty_map, &(uint32_t){(uint32_t)s->pty},
        &(uint32_t){(uint32_t)fd});
    axil_fd_watch(s->pty);
    mux_state_echo(fd, s, ECHO_PTY);
    return 0;
  }
#endif

  struct passwd *id = tty_identity(fd);
  if (!id) {
    tty_refuse(fd, "no authenticated passwd identity",
        "Terminal disabled: no account.\n");
    return -1;
  }
  /* argv[0] set means an explicit program (man): reachable for any identity.
   * A login shell (argv NULL, the sh path) requires a real shell. */
  if ((!argv || !argv[0]) && tty_no_shell(id->pw_shell)) {
    WARN("tty: terminal refused for %s: no shell\n", id->pw_name);
    static const char msg[] = "Terminal disabled for this account.\n";
    axil_write(fd, (void *)msg, sizeof(msg) - 1);
    axil_close(fd);
    return -1;
  }

  struct mux_state *s = mux_ensure(fd);
  if (!s)
    return -1;
  /* The map holds the newest NAWS, which is later than anything in s->wsz when
   * the state was created by mux_ensure() rather than by on_axil_connect(). */
  struct mux_wsz *w = mux_wsz_get(fd);
  if (w)
    s->wsz = w->ws;
  s->priv_child = 0;
  s->pid = command_pty(fd, &s->wsz, (char * const *)argv, id);
  if (s->pid < 0)
    return -1;
  axil_fd_watch(s->pty);
  return 0;
#endif
}

XY_IMPL(int, axil_tty_shell, socket_t, fd)
{
  /* NULL argv selects the connection user's login shell. The gate in
   * axil_tty_exec() has already refused a no-shell account by this point, so
   * there is no fallback left to state here. */
  char *argv[] = { NULL, NULL };
  return axil_tty_exec(fd, argv);
}

XY_IMPL(int, axil_tty_active, socket_t, fd)
{
  struct mux_state *s = mux_get(fd);
  return (s && s->pid > 0) ? 1 : 0;
}

XY_IMPL(int, axil_tty_owns, socket_t, fd)
{
  struct mux_state *s = mux_get(fd);
  return (s && s->owns_client) ? 1 : 0;
}

XY_IMPL(int, axil_tty_attach, socket_t, fd)
{
  /* Create the per-connection state without opening a PTY. mux_ensure() cannot
   * be reused here: it opens a PTY as a side effect, and the point of attach is
   * to negotiate a socket whose PTY does not exist yet -- the shell arrives
   * later, from axil_tty_shell()/axil_tty_exec(), and command_pty() is where
   * ECHO is stated for it. */
  mux_init();
  struct mux_state *s = mux_get(fd);
  if (!s) {
    struct mux_state new_s;
    memset(&new_s, 0, sizeof(new_s));
    new_s.pty = -1;
    new_s.pid = -1;
    /* Not left at the memset's 0, which is ECHO_CLIENT: it has to read as
     * "nothing said yet" or the statement below is suppressed as a no-change and
     * the client is told nothing at all. */
    new_s.echo_owner = ECHO_UNDECLARED;
    /* auto_shell and owns_client stay 0: spawning a shell on first NAWS and
     * claiming the /tty route are both properties of our own route handler,
     * not of a socket somebody else owns. */
    s = mux_put(fd, &new_s);
    if (!s)
      return -1;
  }

  /* WONT ECHO, not WILL. There is no PTY yet, and nothing else on this socket is
   * going to echo either: the module that owns it runs a game there until a
   * command asks for a shell, and a game does not echo its input line. Saying
   * WILL here is the one thing that cannot be true of this moment, and it used to
   * be the only thing said -- so the client sat as a pipe told the server would
   * echo, with no echoer, and every keystroke vanished until a PTY happened to
   * come along. Stating WONT makes the client the echo owner, which is what is
   * actually true, and command_pty() hands the socket over when the driver
   * becomes the owner in its turn. Guarded on the owner, so a second attach is
   * not a new policy but a returning socket still is. */
  mux_state_echo(fd, s, ECHO_CLIENT);
  /* Re-stated unconditionally: the client is a browser terminal that will not
   * send a window size unless asked, and this is a fresh connection. */
  TELNET_CMD(fd, IAC, WONT, TELOPT_SGA);
  TELNET_CMD(fd, IAC, DO, TELOPT_NAWS);
  return 0;
}

static void
do_sh(socket_t fd,
    int argc UNUSED,
    char *argv[] UNUSED)
{
  axil_tty_shell(fd);
}

/* axil hook implementations */

XY_IMPL(int, on_axil_connect, socket_t, fd)
{
  /* axil dispatches this hook to every loaded module for every WebSocket
   * upgrade, whatever route matched. Only claim the one we registered. */
  char doc_uri[BUFSIZ] = "";
  axil_env_get(fd, doc_uri, sizeof(doc_uri), "DOCUMENT_URI");
  if (strcmp(doc_uri, AXIL_TTY_ROUTE) != 0)
    return 0;

#ifdef _WIN32
  WARN("tty: /tty refused on %lld: unsupported on Windows\n", (long long)fd);
  static const char msg[] = "Terminal disabled: unsupported on Windows.\n";
  axil_write(fd, (void *)msg, sizeof(msg) - 1);
  axil_ws_close(fd);
  axil_close(fd);
  return 0;
#else
  /* Refuse before the PTY is born: the upgrade already allocated nothing, and
   * mux state below would be the first allocation. A decline is invisible to
   * axil's upgrade path, so close explicitly or every probe leaks one fd. The
   * refusal text goes out as a frame first (so the client sees why), then the
   * WS close, then the fd -- in that order, or the frames never flush. */
  if (FD_VALID(fd) && (axil_flags(fd) & DF_AUTH_AUTO) &&
      (geteuid() == 0
#if !AXIL_TTY_IOS
       || tty_priv_fd >= 0
#endif
      )) {
    WARN("tty: /tty refused on %lld: automatic (-A) identity\n", (long long)fd);
    static const char msg[] = "Terminal disabled: automatic login.\n";
    axil_write(fd, (void *)msg, sizeof(msg) - 1);
    axil_ws_close(fd);
    axil_close(fd);
    return 0;
  }
  if (!tty_identity(fd)) {
    WARN("tty: /tty refused on %lld: no authenticated passwd identity\n", (long long)fd);
    static const char msg[] = "Terminal disabled: no account.\n";
    axil_write(fd, (void *)msg, sizeof(msg) - 1);
    axil_ws_close(fd);
    axil_close(fd);
    return 0;
  }
#if !AXIL_TTY_IOS
  if (tty_priv_fd >= 0) {
    char ticket[TTY_TICKET_MAX_LEN] = {0};
    int ok = (auth_get_tty_ticket((int)fd, ticket, sizeof(ticket)) == 1 && ticket[0]);
    tty_memzero(ticket, sizeof(ticket));
    if (!ok) {
      WARN("tty: /tty refused on %lld: missing signed tty ticket\n", (long long)fd);
      static const char msg[] = "Terminal disabled: authentication ticket required.\n";
      axil_write(fd, (void *)msg, sizeof(msg) - 1);
      axil_ws_close(fd);
      axil_close(fd);
      return 0;
    }
  }
#endif

  struct mux_state s;
  memset(&s, 0, sizeof(s));
  s.pty = -1;
  s.pid = -1;
  s.echo_owner = ECHO_UNDECLARED;

  /* Send initial TELNET negotiations. WILL ECHO, and only ever once: the PTY
   * created on first NAWS keeps the line discipline's own ECHO, so this is the
   * contract the client codes against -- it stays a pipe and lets the driver
   * echo each keystroke as it arrives. */
  TELNET_CMD(fd, IAC, WILL, TELOPT_ECHO);
  TELNET_CMD(fd, IAC, WONT, TELOPT_SGA);
  TELNET_CMD(fd, IAC, DO, TELOPT_NAWS);
  s.echo_owner = ECHO_PTY;

  CBUG(fcntl(fd, F_SETFL, O_NONBLOCK) == -1,
      "telnet_connected fcntl F_SETFL O_NONBLOCK\n");

  struct mux_state *sp = mux_put(fd, &s);

  /* We are the reader for this connection, but not by claiming it: axil decodes
   * the client's frames and delivers each payload to on_axil_parse, which is
   * axil_tty_input(). The PTY master is opened lazily on first NAWS via
   * axil_tty_shell() (or the jailed privsep worker), avoiding a throwaway PTY. */
  sp->owns_client = 1;

  /* Auto-spawn a shell on first NAWS. Only our own route gets here, so a host
   * module that borrows this PTY (axil-nd's `sh`/`man`) never has a shell
   * appear under it. */
  sp->auto_shell = 1;

  return 0;
#endif
}

XY_IMPL(int, axil_tty_input,
    socket_t, fd,
    unsigned char *, input,
    int, nread)
{
  /* Absent state is normal on a route we do not own: the telnet options are
   * still ours to consume (the geometry is recorded in mux_wsz_map for a PTY
   * that may not exist yet), but there is no PTY to write the remainder to. */
  struct mux_state *s = mux_get(fd);

  int i = 0;

  for (; i < nread && input[i] != IAC; i++);

  if (i == nread)
    i = 0;

  while (i < nread && input[i + 0] == IAC) {
    if (i + 2 >= nread)
      break;                       /* truncated option: leave the rest alone */

    if (input[i + 1] == SB && input[i + 2] == TELOPT_NAWS) {
      if (i + 6 >= nread)
        break;                     /* truncated subnegotiation payload */

      struct winsize wsz;
      memset(&wsz, 0, sizeof(wsz));
      wsz.ws_col = (input[i + 3] << 8) | input[i + 4];
      wsz.ws_row = (input[i + 5] << 8) | input[i + 6];

      mux_wsz_put(fd, &wsz);

      if (s) {
        s->wsz = wsz;
#ifndef _WIN32
        if (s->pty > 0)
          ioctl(s->pty, TIOCSWINSZ, &s->wsz);
#endif
      }

      i += 9;

      /* First NAWS received — spawn shell now that dimensions are set */
      if (s && s->auto_shell && s->pid == -1) {
        s->auto_shell = 0;
        axil_tty_shell(fd);
      }
    } else if (input[i + 1] == DO && input[i + 2] == TELOPT_SGA) {
      i += 3;
    } else if (input[i + 1] == DO) {
      i += 3;
    } else if (input[i + 1] == DONT) {
      i += 3;
    } else if (input[i + 1] == WILL) {
      i += 3;
    } else {
      i++;
    }
  }

  if (s && s->pid > 0 && i < nread) {
    /* Hand the rest to the pty only for a connection this module still owns.
     * mux_get() already rejected a recycled fd, so reaching here means the
     * generation matched; the echo of the socket number and the first bytes is
     * diagnostic for a case that should be impossible, and is opt-in so a
     * silent corruption cannot hide in a normal log. */
    if (getenv("AXIL_TTY_TRACE"))
      fprintf(stderr, "axil_tty: fd=%lld gen=%llu pty=%d pid=%d feeding %d bytes\n",
              (long long)fd, s->gen, s->pty, s->pid, nread - i);
    write(s->pty, input + i, nread - i);
    return -1; /* signal: consumed by PTY, skip cmd_parse */
  }

  return i;
}

XY_IMPL(int, on_axil_parse,
    socket_t, fd,
    unsigned char *, input,
    int, nread)
{
  /* HTTP request bytes are never telnet: the head routes in cmd_parse and a
   * body may legally contain 0xFF, which the IAC scan below would misread as
   * negotiation (and, through the caller's slide, delete the head in front of
   * it -- SECURITY.md S5.5). WebSocket payloads are exempt: shell bytes ride
   * frames and must still reach the PTY. Method list mirrors the one in
   * axil-nd's is_http_method; both answer "does this chunk open with a request
   * line" and nothing more. */
  if (!(axil_flags(fd) & DF_WEBSOCKET) && nread > 5) {
    static const char *const methods[] = {
      "GET ", "POST ", "HEAD ", "PUT ", "OPTIONS ", "DELETE ", "PATCH ", "PRI "
    };
    size_t i = 0;
    while (input[i] == ' ')
      i++;
    for (size_t m = 0; m < sizeof(methods) / sizeof(methods[0]); m++) {
      size_t n = strlen(methods[m]);
      if (i + n < (size_t)nread && strncmp((const char *)input + i, methods[m], n) == 0)
        return 0;
    }
  }
  return axil_tty_input(fd, input, nread);
}

XY_IMPL(int, on_axil_tick, socket_t, fd) {
#ifdef _WIN32
  (void)fd;
  return 0;
#else
  if (!mux_pty_map)
    return 0;

  /* Only a PTY master is ever watched now. The client side is unclaimed, so axil
   * decodes its frames and delivers the payloads to on_axil_parse, and a
   * borrowed socket is handled the same way -- which is what lets a host module
   * such as axil-nd drop its own frame reading entirely. The only descriptors
   * left reaching here are the PTY masters axil_fd_watch() was called on. */

  /* fd here is a watched PTY master — look up the client fd */
  const uint32_t *cfd_p = corm_get(mux_pty_map, &(uint32_t){(uint32_t)fd});

  if (!cfd_p)
    return 0;

  socket_t cfd = (socket_t)*cfd_p;

  struct mux_state *s = mux_get(cfd);
  if (!s) {
    axil_clear_active(fd);
    return -1;
  }

  static char buf[BUFSIZ * 4];
  int ret, status;

  memset(buf, 0, sizeof(buf));
  errno = 0;
  ret = read(fd, buf, sizeof(buf));

  switch (ret) {
    case 0:
      if (!s->priv_child && s->pid > 0 && waitpid(s->pid, &status, WNOHANG) == 0)
        return 0;
      break;
    case -1:
      if (errno == EAGAIN)
        return 0;
      if (errno == EIO) {
        if (!s->priv_child && s->pid > 0 && waitpid(s->pid, &status, WNOHANG) == 0)
          return 0;
        break;
      }
      axil_clear_active(fd);
      return -1;
  default:
    axil_write(cfd, buf, ret);
    goto exit;
  }

#if !AXIL_TTY_IOS
  if (s->priv_child) {
    if (s->pid > 1)
      tty_privsep_request_kill((pid_t)s->pid);
    s->priv_child = 0;
  } else
#endif
  if (s->pid > 1) {
    kill(s->pid, SIGKILL);
  }

  s->pid = -1;
  if (s->pty > 0) {
    axil_fd_unwatch(s->pty);
    if (mux_pty_map)
      corm_del(mux_pty_map, &(uint32_t){(uint32_t)s->pty});
    close(s->pty);
    s->pty = -1;
  }
  /* The child is gone and the PTY above is closed, so this socket has no echoer
   * of its own again and the client has to take the job back -- the mirror image
   * of axil_tty_attach() and of command_pty()'s handover, and the reason a guest
   * who leaves a shell session is not left typing into a dead pipe. This used to
   * re-assert WILL ECHO on the grounds that the policy was fixed per socket, but
   * the policy is not fixed: it tracks whether a PTY exists, and one just stopped
   * existing. */
  mux_state_echo(cfd, s, ECHO_CLIENT);
  TELNET_CMD(cfd, IAC, WONT, TELOPT_SGA);
exit:
  if (ret < 0)
    axil_clear_active(fd);
  return ret;
#endif
}

XY_IMPL(int, on_axil_disconnect, socket_t, fd) {
  if (!mux_map)
    return 0;
  /* Before the mux_state lookup: fd numbers are reused, so a geometry entry
   * left behind here would be applied to whatever connection lands on this fd
   * next — and on a route we do not own there is no mux_state to find. */
  mux_wsz_del(fd);
  struct mux_state *s = mux_get(fd);
  if (!s)
    return 0;

#ifndef _WIN32
#if !AXIL_TTY_IOS
  if (s->priv_child) {
    if (s->pid > 1)
      tty_privsep_request_kill((pid_t)s->pid);
    s->priv_child = 0;
  } else
#endif
  if (s->pid > 1) {
    kill(s->pid, SIGKILL);
  }
  s->pid = -1;
  if (s->pty > 0) {
    axil_fd_unwatch(s->pty);
    if (mux_pty_map)
      corm_del(mux_pty_map, &(uint32_t){(uint32_t)s->pty});
    close(s->pty);
    s->pty = -1;
  }
#endif

  mux_del(fd);
  return 0;
}

/* Asset serving */

static void
serve_htdocs(socket_t fd, const char *file)
{
  char htdocs[PATH_MAX - 1] = AXIL_HTDOCS;
  char path[PATH_MAX];
  /* Server-side override, read from the process environment. It is
   * deliberately not taken from the per-connection request env, which is
   * populated from client input. */
  const char *override = getenv("AXIL_HTDOCS");
  if (override && *override)
    snprintf(htdocs, sizeof(htdocs), "%s", override);
  snprintf(path, sizeof(path), "%s/%s", htdocs, file);
  axil_sendfile(fd, path);
}

static int
handle_axil_tty_js(socket_t fd, char *body)
{
  (void)body;
  serve_htdocs(fd, "axil-tty.js");
  return 0;
}

static int
handle_axil_tty_css(socket_t fd, char *body)
{
  (void)body;
  serve_htdocs(fd, "axil-tty.css");
  return 0;
}

static int
handle_demo_js(socket_t fd, char *body)
{
  (void)body;
  serve_htdocs(fd, "demo.js");
  return 0;
}

int
axil_tty_handle_tty(socket_t fd, char *body)
{
  (void)body;
  char key[ENV_VALUE_LEN] = {0};
  if (axil_env_get(fd, key, sizeof(key), "HTTP_SEC_WEBSOCKET_KEY") == 0) {
    axil_ws_upgrade(fd);
    /* No axil_fd_watch() here on purpose. This used to be mandatory, with a
     * comment saying so: axil did not route WebSocket frames through
     * on_axil_parse, so a module had to claim the socket and read them from
     * on_axil_tick. axil now decodes the frame itself and hands the payload to
     * on_axil_parse, so the client needs no claim at all -- and claiming it
     * would be actively wrong. axil_fd_watch() sets DF_EXTERN, which takes the
     * descriptor out of descr_read() and gives it to axil_fd_tick() instead,
     * so this module's own on_axil_tick would get the frames and
     * on_axil_parse would never see a byte. */
    return 0;
  }
  serve_htdocs(fd, "index.html");
  return 0;
}

/* Module entry points */

#if !defined(_WIN32) && !AXIL_TTY_IOS
XY_IMPL(int, on_axil_post_chroot, void)
{
  unsigned char key[32];
  if (axil_privsep_key(key) != 0)
    return 0;

  uid_t drop_uid = geteuid();
  gid_t drop_gid = getegid();
  if (axil_drop_ids(&drop_uid, &drop_gid) != 0) {
    tty_memzero(key, sizeof(key));
    fprintf(stderr, "axil-tty: FATAL: failed to query drop uid/gid for privsep\n");
    return -1;
  }

  int rc = tty_privsep_start_with_key(key, drop_uid, drop_gid);
  tty_memzero(key, sizeof(key));
  if (rc != 0) {
    fprintf(stderr, "axil-tty: FATAL: failed to start privsep PTY worker\n");
    return -1;
  }
  return 0;
}

XY_IMPL(int, on_axil_exit, int, i)
{
  (void)i;
  tty_privsep_stop();
  return 0;
}
#endif

void
xy_install(void)
{
  /* Allocate corm types and maps */
  mux_init();

  /* Register the shell command */
  axil_register("sh", do_sh, CF_NOTRIM);

  /* Serve browser terminal assets */
  axil_register_handler("GET:/axil-tty.js",  handle_axil_tty_js);
  axil_register_handler("GET:/axil-tty.css", handle_axil_tty_css);
  axil_register_handler("GET:/demo.js",      handle_demo_js);
  axil_register_handler("GET:" AXIL_TTY_ROUTE, axil_tty_handle_tty);
}
