#include "system_info.h"

#include <windows.h>

#include <intrin.h>

#include <cstdlib>
#include <cstring>

namespace {

std::string windowsValue(const char* name) {
    char text[64] = {};
    DWORD size = sizeof(text) - 1;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", name, RRF_RT_REG_SZ, nullptr, text, &size) !=
        ERROR_SUCCESS)
        return {};
    return text;
}

std::string processor() {
    int id[4] = {};
    __cpuid(id, int(0x80000000));
    if (unsigned(id[0]) < 0x80000004u) return "unknown";
    char name[49] = {};
    for (int i = 0; i < 3; ++i) {
        __cpuid(id, int(0x80000002) + i);
        std::memcpy(name + i * 16, id, 16);
    }
    std::string s = name;
    const size_t first = s.find_first_not_of(' '), last = s.find_last_not_of(' ');
    return first == std::string::npos ? "unknown" : s.substr(first, last - first + 1);
}

} // namespace

std::string systemInfo(VkPhysicalDevice device) {
    VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    vkGetPhysicalDeviceProperties2(device, &properties);
    std::string s = std::string("Graphics card: ") + properties.properties.deviceName + "\nDriver: " + driver.driverName + " " + driver.driverInfo;
    s += "\nProcessor: " + processor();
    MEMORYSTATUSEX memory{sizeof(memory)};
    if (GlobalMemoryStatusEx(&memory)) s += "\nMemory: " + std::to_string((memory.ullTotalPhys + (1ull << 29)) >> 30) + " GB";
    const std::string build = windowsValue("CurrentBuild"), release = windowsValue("DisplayVersion");
    s += std::string("\nWindows: ") + (std::atoi(build.c_str()) >= 22000 ? "11" : "10") + (release.empty() ? "" : " " + release) + " (build " + build + ")";
    return s;
}

std::string urlEncoded(const std::string& text) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : text) {
        if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || std::strchr("-_.~", c)) out += char(c);
        else out += '%', out += hex[c >> 4], out += hex[c & 15];
    }
    return out;
}
