// Thin, defensive helpers over the REFramework plugin C API.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "../../third_party/reframework/API.h"
}

namespace vam::re {

void init(const REFrameworkPluginInitializeParam* param);
const REFrameworkPluginInitializeParam* param();
const REFrameworkSDKData* sdk();

void log_info(const char* fmt, ...);
void log_warn(const char* fmt, ...);
void log_error(const char* fmt, ...);

// true if [p, p+size) is committed, readable memory (cheap VirtualQuery check, cached per page)
bool readable(const void* p, size_t size = sizeof(void*));

template <typename T>
bool safe_read(uintptr_t addr, T& out) {
    if (addr == 0 || !readable((const void*)addr, sizeof(T))) return false;
    std::memcpy(&out, (const void*)addr, sizeof(T));
    return true;
}

REFrameworkTypeDefinitionHandle find_type(const char* name);
REFrameworkMethodHandle find_method(const char* type, const char* method);
REFrameworkMethodHandle find_method(REFrameworkTypeDefinitionHandle t, const char* method);

struct InvokeResult {
    bool ok{false};
    alignas(16) uint8_t bytes[136]{}; // reframework::InvokeRet (128 bytes + exception flag)

    void* ptr() const { void* p; std::memcpy(&p, bytes, sizeof(p)); return p; }
    bool boolean() const { return bytes[0] != 0; }
    template <typename T> T as() const { T v; std::memcpy(&v, bytes, sizeof(T)); return v; }
};

InvokeResult invoke(REFrameworkMethodHandle m, void* thisptr, void** args = nullptr, unsigned int nargs = 0);
inline InvokeResult invoke(REFrameworkMethodHandle m, void* thisptr, void* arg0) {
    void* a[1] = {arg0};
    return invoke(m, thisptr, a, 1);
}

// Calls a method by name on a managed object (looked up on the object's runtime type).
InvokeResult call(void* obj, const char* method);
InvokeResult call(void* obj, const char* method, void* arg0);
InvokeResult call_args(void* obj, const char* method, void** args, unsigned int nargs);

// Instance fields of a managed object's type and its parent types (TDB reflection).
struct FieldInfo {
    REFrameworkFieldHandle handle;
    std::string name;
    std::string type_name;
    bool value_type_owner; // declared on a value type
};
std::vector<FieldInfo> instance_fields(void* managed);
void* field_data(const FieldInfo& f, void* obj); // pointer to the field's data inside obj

bool is_managed(void* p);
REFrameworkTypeDefinitionHandle type_of(void* managed);
std::string type_name(REFrameworkTypeDefinitionHandle t);
bool is_a(void* managed, const char* type_name);

void* managed_singleton(const char* name);
void* native_singleton(const char* name);
void* type_instance(const char* type_name); // TypeDefinition::get_instance (native singletons)
void* system_type(const char* name); // System.Type for getComponent

std::string read_string(void* system_string); // System.String -> UTF-8
int array_count(void* system_array);
void* array_element(void* system_array, int index); // reference-type arrays only

// Reflection property getter (native "via." properties not in the TDB)
bool get_reflection_property(void* obj, const char* name, void* out, size_t out_size);

} // namespace vam::re
