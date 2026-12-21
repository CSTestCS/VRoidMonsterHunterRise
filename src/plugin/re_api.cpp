#include "re_api.hpp"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <unordered_map>

namespace vam::re {
namespace {
const REFrameworkPluginInitializeParam* g_param{};

void vlog(void (*fn)(const char*, ...), const char* fmt, va_list ap) {
    char buf[2048];
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    if (fn) fn("[VRoidAvatar] %s", buf);
}
} // namespace

void init(const REFrameworkPluginInitializeParam* p) { g_param = p; }
const REFrameworkPluginInitializeParam* param() { return g_param; }
const REFrameworkSDKData* sdk() { return g_param->sdk; }

void log_info(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(g_param ? g_param->functions->log_info : nullptr, fmt, ap);
    va_end(ap);
}
void log_warn(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(g_param ? g_param->functions->log_warn : nullptr, fmt, ap);
    va_end(ap);
}
void log_error(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(g_param ? g_param->functions->log_error : nullptr, fmt, ap);
    va_end(ap);
}

bool readable(const void* p, size_t size) {
    if (p == nullptr) return false;
    const uintptr_t start = (uintptr_t)p;
    if (start < 0x10000 || start > 0x7FFFFFFFFFFFull) return false;
    const uintptr_t end = start + size;
    uintptr_t cur = start;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery((const void*)cur, &mbi, sizeof(mbi)) == 0) return false;
        if (mbi.State != MEM_COMMIT) return false;
        const DWORD prot = mbi.Protect & 0xFF;
        if ((mbi.Protect & PAGE_GUARD) || prot == PAGE_NOACCESS || prot == PAGE_EXECUTE) return false;
        cur = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return true;
}

REFrameworkTypeDefinitionHandle find_type(const char* name) {
    auto s = sdk();
    auto tdb = s->functions->get_tdb();
    return tdb ? s->tdb->find_type(tdb, name) : nullptr;
}

REFrameworkMethodHandle find_method(const char* type, const char* method) {
    auto s = sdk();
    auto tdb = s->functions->get_tdb();
    return tdb ? s->tdb->find_method(tdb, type, method) : nullptr;
}

REFrameworkMethodHandle find_method(REFrameworkTypeDefinitionHandle t, const char* method) {
    return t ? sdk()->type_definition->find_method(t, method) : nullptr;
}

InvokeResult invoke(REFrameworkMethodHandle m, void* thisptr, void** args, unsigned int nargs) {
    InvokeResult r;
    if (m == nullptr) return r;
    const auto res = sdk()->method->invoke(m, thisptr, args, nargs * (unsigned int)sizeof(void*), r.bytes, sizeof(r.bytes));
    r.ok = res == REFRAMEWORK_ERROR_NONE;
    return r;
}

namespace {
std::mutex g_method_cache_mtx;
std::unordered_map<std::string, REFrameworkMethodHandle> g_method_cache;

REFrameworkMethodHandle method_on_object(void* obj, const char* method) {
    auto t = type_of(obj);
    if (t == nullptr) return nullptr;
    char key[512];
    std::snprintf(key, sizeof(key), "%p|%s", (void*)t, method);
    std::lock_guard lk{g_method_cache_mtx};
    if (auto it = g_method_cache.find(key); it != g_method_cache.end()) return it->second;
    auto m = find_method(t, method);
    g_method_cache[key] = m;
    return m;
}
} // namespace

InvokeResult call(void* obj, const char* method) {
    if (!is_managed(obj)) return {};
    return invoke(method_on_object(obj, method), obj, nullptr, 0);
}

InvokeResult call_args(void* obj, const char* method, void** args, unsigned int nargs) {
    if (obj == nullptr) return {};
    return invoke(method_on_object(obj, method), obj, args, nargs);
}

std::vector<FieldInfo> instance_fields(void* managed) {
    std::vector<FieldInfo> out;
    auto t = type_of(managed);
    const auto* td = sdk()->type_definition;
    const auto* fd = sdk()->field;
    for (int depth = 0; t != nullptr && depth < 12; ++depth, t = td->get_parent_type(t)) {
        const unsigned int n = td->get_num_fields(t);
        if (n == 0 || n > 4096) continue;
        std::vector<REFrameworkFieldHandle> fs(n);
        unsigned int count = 0;
        if (td->get_fields(t, fs.data(), (unsigned int)(n * sizeof(REFrameworkFieldHandle)), &count) != REFRAMEWORK_ERROR_NONE) continue;
        if (count > n) count = n;
        for (unsigned int i = 0; i < count; ++i) {
            const auto f = fs[i];
            if (f == nullptr || fd->is_static(f)) continue;
            const char* nm = fd->get_name(f);
            out.push_back({f, nm ? nm : "", type_name(fd->get_type(f)), false});
        }
    }
    return out;
}

void* field_data(const FieldInfo& f, void* obj) {
    if (obj == nullptr || f.handle == nullptr) return nullptr;
    return sdk()->field->get_data_raw(f.handle, obj, f.value_type_owner);
}

InvokeResult call(void* obj, const char* method, void* arg0) {
    if (!is_managed(obj)) return {};
    void* a[1] = {arg0};
    return invoke(method_on_object(obj, method), obj, a, 1);
}

bool is_managed(void* p) {
    if (p == nullptr || !readable(p, 0x10)) return false;
    return sdk()->managed_object->is_managed_object(p);
}

REFrameworkTypeDefinitionHandle type_of(void* managed) {
    if (!is_managed(managed)) return nullptr;
    return sdk()->managed_object->get_type_definition((REFrameworkManagedObjectHandle)managed);
}

std::string type_name(REFrameworkTypeDefinitionHandle t) {
    if (t == nullptr) return {};
    char buf[512]{};
    unsigned int len = 0;
    if (sdk()->type_definition->get_full_name(t, buf, sizeof(buf), &len) != REFRAMEWORK_ERROR_NONE) return {};
    return std::string{buf};
}

bool is_a(void* managed, const char* name) {
    auto t = type_of(managed);
    return t != nullptr && sdk()->type_definition->is_derived_from_by_name(t, name);
}

void* managed_singleton(const char* name) { return sdk()->functions->get_managed_singleton(name); }
void* native_singleton(const char* name) { return sdk()->functions->get_native_singleton(name); }
void* type_instance(const char* type_name) {
    auto t = find_type(type_name);
    return t ? sdk()->type_definition->get_instance(t) : nullptr;
}

void* system_type(const char* name) { return sdk()->functions->typeof_(name); }

std::string read_string(void* s) {
    if (!is_managed(s)) return {};
    int32_t len = 0;
    if (!safe_read((uintptr_t)s + 0x10, len) || len <= 0 || len > 4096) return {};
    const wchar_t* data = (const wchar_t*)((uintptr_t)s + 0x14);
    if (!readable(data, (size_t)len * sizeof(wchar_t))) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, data, len, nullptr, 0, nullptr, nullptr);
    std::string out((size_t)std::max(n, 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, data, len, out.data(), n, nullptr, nullptr);
    return out;
}

int array_count(void* arr) {
    if (!is_managed(arr)) return 0;
    int32_t n = 0;
    if (!safe_read((uintptr_t)arr + 0x1C, n) || n < 0 || n > 1 << 20) return 0;
    return n;
}

void* array_element(void* arr, int index) {
    if (index < 0 || index >= array_count(arr)) return nullptr;
    void* p = nullptr;
    safe_read((uintptr_t)arr + 0x20 + (uintptr_t)index * sizeof(void*), p);
    return p;
}

bool get_reflection_property(void* obj, const char* name, void* out, size_t out_size) {
    if (!is_managed(obj)) return false;
    auto desc = sdk()->managed_object->get_reflection_property_descriptor((REFrameworkManagedObjectHandle)obj, name);
    if (desc == nullptr) return false;
    auto getter = sdk()->reflection_property->get_getter(desc);
    if (getter == nullptr) return false;
    alignas(16) uint8_t buf[256]{};
    getter(desc, (REFrameworkManagedObjectHandle)obj, buf);
    std::memcpy(out, buf, std::min(out_size, sizeof(buf)));
    return true;
}

} // namespace vam::re
