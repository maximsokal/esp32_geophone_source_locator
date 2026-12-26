#pragma once

#include <stdint.h>
#include "pb2_protocol.h"

/* The reply starts with the sequence of its request, independent of link epochs. */
enum {
    PB2_MSG_FILE_REQUEST = 0x24,
    PB2_MSG_FILE_RESPONSE = 0x25,
    PB2_MSG_RECORD_QUERY = 0x26,
    PB2_MSG_RECORD_RESULT = 0x27,
    PB2_MSG_ARCHIVE_SUBMIT = 0x28,
    PB2_MSG_ARCHIVE_POLL = 0x29,
    /* STATUS flags carry work percent (1..90), 0 for legacy/no estimate.
     * The v1 reply layout, attempt identity and terminal status stay unchanged. */
    PB2_MSG_ARCHIVE_STATUS = 0x2a,
    PB2_MSG_SHUTDOWN_SAFE = 0x32,
};

/* CAPABILITIES header flag. Request: LE attempt u64 + NUL-terminated session
 * path. Response: LE request sequence u32, state u32, attempt u64. */
#define PB2_CAP_ARCHIVE_V1 0x01U
enum { PB2_ARCHIVE_RUNNING = 1, PB2_ARCHIVE_DONE, PB2_ARCHIVE_FAILED, PB2_ARCHIVE_BUSY,
       PB2_ARCHIVE_STATUS_BYTES = 16 };

/* ESP32 HELLO opt-in for printable STORAGE_STATUS summaries, version in flags. */
#define PB2_FEATURE_STORAGE_DIAGNOSTICS 0x10U
#define PB2_STORAGE_DIAGNOSTICS_V1 1U
#define PB2_STORAGE_LINK_OPEN "LINK_OPEN"

/* Optional START extension before the absolute path. Four little-endian
 * float32 scales (uV/code), followed by four additive offsets (uV). */
#define PB2_RECORD_CAL_MAGIC "GC01"
#define PB2_RECORD_CAL_BYTES 36U

enum {
    PB2_FS_HEADER_BYTES = 20,
    PB2_FS_DATA_BYTES = PB2_PROTO_MAX_PAYLOAD - PB2_FS_HEADER_BYTES,
    PB2_RECORD_START_BYTES = 12,
    PB2_RECORD_RESULT_EPOCH_OFFSET = 28,
    PB2_RECORD_RESULT_BYTES = 32,
};

/* On FILE_RESPONSE the flag advertises replay support. On FILE_REQUEST it
 * binds the operation to the target PB2 boot epoch in session_epoch. */
#define PB2_FILE_FLAG_PEER_EPOCH 0x01U
/* FILE_RESPONSE advertises lookup support. FILE_REQUEST with this flag
 * retrieves a matching outcome without submitting any new operation. */
#define PB2_FILE_FLAG_RECEIPT_ONLY 0x02U
/* A successful INFO reply requested by the deployed worker needs an ACK. */
#define PB2_FILE_FLAG_VERIFY_INFO 0x04U

typedef enum {
    PB2_FS_INFO = 1, PB2_FS_OPEN, PB2_FS_CLOSE, PB2_FS_READ, PB2_FS_WRITE,
    PB2_FS_SEEK, PB2_FS_STAT, PB2_FS_FSTAT, PB2_FS_OPENDIR, PB2_FS_READDIR,
    PB2_FS_CLOSEDIR, PB2_FS_MKDIR, PB2_FS_RMDIR, PB2_FS_RENAME, PB2_FS_UNLINK,
    PB2_FS_FSYNC, PB2_FS_TRUNCATE, PB2_FS_READ_AT,
} pb2_fs_op_t;

enum {
    PB2_FS_OPEN_READ = 1, PB2_FS_OPEN_WRITE = 2, PB2_FS_OPEN_CREATE = 4,
    PB2_FS_OPEN_EXCL = 8, PB2_FS_OPEN_TRUNC = 16, PB2_FS_OPEN_APPEND = 32,
    PB2_FS_REGULAR = 1, PB2_FS_DIRECTORY = 2,
};

typedef enum {
    PB2_FS_OK = 0, PB2_FS_IO, PB2_FS_NOENT, PB2_FS_EXIST, PB2_FS_NOTDIR,
    PB2_FS_ISDIR, PB2_FS_NOSPC, PB2_FS_BUSY, PB2_FS_INVAL, PB2_FS_BADF,
    PB2_FS_ACCES, PB2_FS_NOTEMPTY, PB2_FS_OVERFLOW, PB2_FS_UNKNOWN_OUTCOME,
} pb2_fs_status_t;

typedef enum {
    PB2_RECORD_IDLE = 0, PB2_RECORD_ACTIVE, PB2_RECORD_COMPLETED, PB2_RECORD_INTERRUPTED,
} pb2_record_state_t;

static inline uint32_t pb2_storage_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t pb2_storage_get_u64(const uint8_t *p)
{
    return pb2_storage_get_u32(p) | ((uint64_t)pb2_storage_get_u32(p + 4) << 32);
}

static inline void pb2_storage_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline void pb2_storage_put_u64(uint8_t *p, uint64_t v)
{
    pb2_storage_put_u32(p, (uint32_t)v);
    pb2_storage_put_u32(p + 4, (uint32_t)(v >> 32));
}

static inline bool pb2_storage_reply_matches(uint8_t type, const uint8_t *data, uint16_t size, uint32_t sequence)
{
    const unsigned minimum = type == PB2_MSG_FILE_RESPONSE ? (unsigned)PB2_FS_HEADER_BYTES :
                             type == PB2_MSG_ARCHIVE_STATUS ? (unsigned)PB2_ARCHIVE_STATUS_BYTES :
                             type == PB2_MSG_RECORD_RESULT ? (unsigned)PB2_RECORD_RESULT_BYTES : 0U;
    return minimum != 0U && data != NULL && size >= minimum &&
           size <= PB2_PROTO_MAX_PAYLOAD && pb2_storage_get_u32(data) == sequence;
}
