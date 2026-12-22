#ifndef R2R_PRIMITIVE_ABI_H
#define R2R_PRIMITIVE_ABI_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define R2R_PRIMITIVE_ABI_VERSION 1u
/* Buffers are owned by the producer and released through that producer's API. */
typedef struct r2r_buffer_v1 { const uint8_t* data; size_t size; } r2r_buffer_v1;
/* Borrowed values are valid only for the duration of call_value / its receiver.
 * Object children carry names; array children do not. Scalar holds an integer,
 * boolean (0/1), or IEEE-754 double bits. No C++ object crosses this boundary. */
#define R2R_VALUE_NULL 0u
#define R2R_VALUE_BOOL 1u
#define R2R_VALUE_UINT 2u
#define R2R_VALUE_INT 3u
#define R2R_VALUE_FLOAT 4u
#define R2R_VALUE_STRING 5u
#define R2R_VALUE_ARRAY 6u
#define R2R_VALUE_OBJECT 7u
/* Stream-only packed values, negotiated through R2R_HOST_CAP_STREAM_BYTES. */
#define R2R_VALUE_BYTES 8u
typedef struct r2r_value_v1 {
    uint32_t kind;
    const char* name;
    size_t name_size;
    const void* data;
    size_t size;
    uint64_t scalar;
} r2r_value_v1;
typedef int (*r2r_value_receiver_v1)(void*, const r2r_value_v1*);
typedef struct r2r_host_v1 {
    uint32_t abi_version;
    size_t struct_size;
    void* context;
    int (*call)(void*, const char* operation, const char* request_json,
                const uint8_t* data, size_t size, r2r_buffer_v1* result);
    void (*release)(r2r_buffer_v1);
    /* Optional tail; old hosts expose only R2R_HOST_V1_BASE_SIZE bytes. */
    uint64_t capabilities;
    int (*call_value)(void*, const char* operation, const char* request_json,
                      const r2r_value_v1* input, r2r_value_receiver_v1 receiver,
                      void* receiver_context, r2r_buffer_v1* error);
} r2r_host_v1;
#define R2R_HOST_V1_BASE_SIZE offsetof(r2r_host_v1, capabilities)
#define R2R_HOST_CAP_TOPIC_VALUE 1u
#define R2R_HOST_CAP_RPC_VALUE 2u
#define R2R_HOST_CAP_VALUE_ARGS 4u
#define R2R_HOST_CAP_LOCAL_RPC 8u
/* call_value supports read_json, write_json and cancelled with borrowed values. */
#define R2R_HOST_CAP_STREAM_VALUE 16u
#define R2R_HOST_CAP_STREAM_BYTES 32u
#define R2R_NATIVE_CAP_SERVE 1u
#define R2R_NATIVE_CAP_ARBITRATE 2u
#define R2R_NATIVE_CAP_EXECUTE 4u
#define R2R_NATIVE_CAP_ARBITRATION_V2 8u
#define R2R_NATIVE_CAP_STATE 16u
#define R2R_NATIVE_CAP_MERGE_STATE 32u
#define R2R_NATIVE_CAP_STREAM 64u
#define R2R_NATIVE_CAP_STREAM_AGGREGATE 128u
typedef struct r2r_plugin_v1 {
    uint32_t abi_version;
    size_t struct_size;
    const char* primitive_id;
    void* (*create)(r2r_buffer_v1* error);
    int (*init)(void*, const char* config_json, r2r_buffer_v1* error);
    int (*execute)(void*, const r2r_host_v1*, const char* context_json, r2r_buffer_v1* result);
    int (*cleanup)(void*, r2r_buffer_v1* error);
    void (*destroy)(void*);
    void (*release)(r2r_buffer_v1);
    /* Optional tail; inspect struct_size before reading these members. */
    uint64_t capabilities;
    int (*invoke)(void*, const r2r_host_v1*, const char* context_json, r2r_buffer_v1* result);
    int (*configure)(void*, const char* config_json, r2r_buffer_v1* error);
    int (*setup)(void*, r2r_buffer_v1* error);
    int (*teardown)(void*, r2r_buffer_v1* error);
    /* Optional state-transfer tail. Check struct_size and capabilities first. */
    int (*state)(void*, const char* operation, const char* context_json, r2r_buffer_v1* result);
    /* Optional legacy Stream and broadcast aggregation entry. */
    int (*stream)(void*, const r2r_host_v1*, const char* context_json, r2r_buffer_v1* result);
} r2r_plugin_v1;
#define R2R_PLUGIN_V1_BASE_SIZE offsetof(r2r_plugin_v1, capabilities)
#define R2R_PLUGIN_V1_HANDLER_SIZE offsetof(r2r_plugin_v1, state)
#define R2R_PLUGIN_V1_STATE_SIZE offsetof(r2r_plugin_v1, stream)
typedef const r2r_plugin_v1* (*r2r_plugin_entry_v1)(void);
#ifdef __cplusplus
}
#endif
#endif
