#include <r2r/primitive_abi.h>
#include <cstring>

// Original ABI v1 descriptor without the optional handler tail.
struct LegacyPlugin {
    uint32_t abi_version;size_t struct_size;const char* primitive_id;
    void* (*create)(r2r_buffer_v1*);
    int (*init)(void*,const char*,r2r_buffer_v1*);
    int (*execute)(void*,const r2r_host_v1*,const char*,r2r_buffer_v1*);
    int (*cleanup)(void*,r2r_buffer_v1*);
    void (*destroy)(void*);
    void (*release)(r2r_buffer_v1);
};
void* create(r2r_buffer_v1*) { return new int(0); }
int init(void*,const char*,r2r_buffer_v1*) { return 1; }
int execute(void* value,const r2r_host_v1*,const char*,r2r_buffer_v1* out) {
    ++*static_cast<int*>(value);
    const char* text="{\"legacy\":true}";const auto size=std::strlen(text);
    auto data=new uint8_t[size];std::memcpy(data,text,size);*out={data,size};return 1;
}
int cleanup(void*,r2r_buffer_v1*) { return 1; }
void destroy(void* value) { delete static_cast<int*>(value); }
void release(r2r_buffer_v1 value) { delete[] value.data; }
extern "C" const r2r_plugin_v1* r2r_get_plugin_v1() {
    static LegacyPlugin plugin{1,sizeof(LegacyPlugin),"R2R.Test.Handler",create,init,execute,cleanup,destroy,release};
    return reinterpret_cast<const r2r_plugin_v1*>(&plugin);
}
