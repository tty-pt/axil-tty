#ifndef AXIL_TTY_PRIVSEP_H
#define AXIL_TTY_PRIVSEP_H

#ifndef _WIN32

#include <pwd.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

int tty_privsep_start_with_key(const unsigned char key[32],
                               uid_t www_uid, gid_t www_gid);
void tty_privsep_stop(void);

int tty_privsep_policy_check_pw(const struct passwd *pw, int ticket_uid,
                                uid_t www_uid, char *reason, size_t reason_len);
int tty_privsep_validate_man_arg(const char *arg, int by_path);

int tty_privsep_request_shell(const char *username, const char *ticket,
                              uint16_t rows, uint16_t cols,
                              int *pty_fd_out, pid_t *pid_out,
                              char *reason, size_t reason_len);
int tty_privsep_request_man(int by_path, const char *man_arg,
                            uint16_t rows, uint16_t cols,
                            int *pty_fd_out, pid_t *pid_out,
                            char *reason, size_t reason_len);
int tty_privsep_request_kill(pid_t child_pid);

#endif /* !_WIN32 */

#endif /* AXIL_TTY_PRIVSEP_H */
