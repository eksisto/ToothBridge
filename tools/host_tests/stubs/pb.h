#pragma once
// Minimal host-test stub for nanopb's pb.h, enough for the generated
// toothpacket.pb.h types SecureSession.h includes. The SecureSession host
// tests do not encode or decode protobuf messages.

#include <cstddef>
#include <cstdint>

#define PB_PROTO_HEADER_VERSION 40

typedef uint_least16_t pb_size_t;
typedef uint8_t pb_byte_t;

#define PB_BYTES_ARRAY_T(n) \
    struct {                \
        pb_size_t size;     \
        pb_byte_t bytes[n]; \
    }

typedef struct pb_msgdesc_s pb_msgdesc_t;
typedef struct pb_istream_s pb_istream_t;
typedef struct pb_field_s pb_field_t;
