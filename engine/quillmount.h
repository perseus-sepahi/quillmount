/* Shared declarations for the quillmount command line tool. */
#ifndef QUILLMOUNT_H
#define QUILLMOUNT_H

#define QUILLMOUNT_VERSION "1.0.0"

/*
 * Mounts made by quillmount have "<.../quillmount-<bsdname>.sock>:/<label>" as their
 * source, which is how `quillmount list` and the app recognise them.
 */
#define QUILLMOUNT_SOCK_PREFIX "quillmount-"

void q_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int q_run(char *const argv[], int quiet, int timeout_s);
int q_usage(void);

/* da.c */
int q_daemon(int argc, char **argv, const char *self);
int q_list(void);
int q_da_unmount(const char *bsd, double timeout);

#endif
