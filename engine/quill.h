/* Shared declarations for the quillfs command line tool. */
#ifndef QUILL_H
#define QUILL_H

#define QUILL_VERSION "1.0.0"

/*
 * Mounts made by quillfs have "<.../quill-<bsdname>.sock>:/<label>" as their
 * source, which is how `quillfs list` and the app recognise them.
 */
#define QUILL_SOCK_PREFIX "quill-"

void q_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int q_run(char *const argv[], int quiet, int timeout_s);
int q_usage(void);

/* da.c */
int q_daemon(int argc, char **argv, const char *self);
int q_list(void);
int q_da_unmount(const char *bsd, double timeout);

#endif
