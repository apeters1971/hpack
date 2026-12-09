#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void* mz_stream_http_create(void);
void mz_stream_http_delete(void** stream);
void* mz_stream_http_get_interface(void);

int32_t mz_stream_http_open(void* stream, const char* path, int32_t mode);
int32_t mz_stream_http_is_open(void* stream);
int32_t mz_stream_http_read(void* stream, void* buf, int32_t size);
int32_t mz_stream_http_write(void* stream, const void* buf, int32_t size);
int64_t mz_stream_http_tell(void* stream);
int32_t mz_stream_http_seek(void* stream, int64_t offset, int32_t origin);
int32_t mz_stream_http_close(void* stream);
int32_t mz_stream_http_error(void* stream);

#ifdef __cplusplus
}
#endif
