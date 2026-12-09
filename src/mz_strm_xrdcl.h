#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void* mz_stream_xrdcl_create(void);
void mz_stream_xrdcl_delete(void** stream);
void* mz_stream_xrdcl_get_interface(void);

int32_t mz_stream_xrdcl_open(void* stream, const char* path, int32_t mode);
int32_t mz_stream_xrdcl_is_open(void* stream);
int32_t mz_stream_xrdcl_read(void* stream, void* buf, int32_t size);
int32_t mz_stream_xrdcl_write(void* stream, const void* buf, int32_t size);
int64_t mz_stream_xrdcl_tell(void* stream);
int32_t mz_stream_xrdcl_seek(void* stream, int64_t offset, int32_t origin);
int32_t mz_stream_xrdcl_close(void* stream);
int32_t mz_stream_xrdcl_error(void* stream);

#ifdef __cplusplus
}
#endif
