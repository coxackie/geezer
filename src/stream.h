#ifndef GEEZER_STREAM_H
#define GEEZER_STREAM_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct geezer_stream geezer_stream;
/* Open copies the inputs and prepares state without network I/O. Read/size
 * may block and belong on GStreamer's worker; no audio is written to disk.
 * The caller may cancel from another thread. All other calls on one stream
 * must be serialized, and close follows the final read. */
geezer_stream *geezer_stream_open(const char *url, const char *track_id,
                            const char *cbc, char *error, size_t error_size);
ssize_t geezer_stream_read(geezer_stream *stream, void *buffer, size_t length);
int64_t geezer_stream_seek(geezer_stream *stream, int64_t offset);
int64_t geezer_stream_size(geezer_stream *stream);
void geezer_stream_cancel(geezer_stream *stream);
/* Call only after the cancelled operation has returned (e.g. GstBaseSrc's
 * unlock_stop), to allow a flushing seek to resume this stream. */
void geezer_stream_resume(geezer_stream *stream);
void geezer_stream_close(geezer_stream *stream);
const char *geezer_stream_error(const geezer_stream *stream);

#ifdef GEEZER_TESTING
/* Socketpair-backed HTTP fixtures; absent from production builds. */
void geezer_stream_test_connect_fd(geezer_stream *stream, int fd);
#endif

#endif
