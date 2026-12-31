#pragma once

#include <volk.h>

#include <string>

// What an issue's report needs to know of this computer: its graphics card and driver, processor, memory and Windows
// version, a line each ("Graphics card: ..."). Nothing that says whose it is (no names, folders or serial numbers).
std::string systemInfo(VkPhysicalDevice device);

// A text as it goes in a web address.
std::string urlEncoded(const std::string& text);
