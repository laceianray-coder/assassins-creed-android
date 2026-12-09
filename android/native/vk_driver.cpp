// Custom Vulkan driver loader via libadrenotools (BSD-2-Clause).
// On Qualcomm Adreno 6xx/7xx (where proprietary Vulkan 1.1 drivers exhibit GMEM binning /
// depth / tile-duplication artifacts in DXVK 1.9, crash on some 6xx ROMs, and lack BC1-3
// compression — inflating texture RAM 4x-8x on 6 GB devices), AC_VK_DRIVER=auto automatically
// loads the bundled open-source MIT Mesa Turnip driver (libvulkan_turnip.so) from
// nativeLibraryDir, falling back safely to the system Vulkan driver on Adreno 8xx and
// non-Qualcomm GPUs (e.g. MediaTek Dimensity / Mali / Immortalis).
//
// GPU detection uses BOTH /sys/class/kgsl/kgsl-3d0/gpu_model AND a SELinux-safe system
// libvulkan.so vkGetPhysicalDeviceProperties probe so Auto-Turnip works reliably on
// Android 13/14+ OEM ROMs that block kgsl sysfs.
#include <android/log.h>
#include <dlfcn.h>
#include <unistd.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#ifdef AC_ADRENOTOOLS
#include <sys/system_properties.h>
#include <adrenotools/driver.h>
#include <vulkan/vulkan.h>
#endif

extern "C" void dxvkAndroidSetInstanceProcAddr(void* entry);

static char g_vk_summary[320] = "Vulkan driver: System (default)";
static char g_vk_gpu[128] = "unknown";
extern "C" const char* acGetVulkanDriverSummary(void) { return g_vk_summary; }
extern "C" const char* acGetDetectedGpu(void) { return g_vk_gpu; }

static void setSummary(const char* fmt, const char* a, const char* b = "", const char* c = "") {
    std::snprintf(g_vk_summary, sizeof(g_vk_summary), fmt, a ? a : "", b ? b : "", c ? c : "");
    __android_log_print(ANDROID_LOG_INFO, "ACRecomp", "%s", g_vk_summary);
}

#ifdef AC_ADRENOTOOLS
static bool probeVulkanDriverHasAdapter(void* gipaRaw, std::string* outName = nullptr) {
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(gipaRaw);
    if (!gipa) return false;
    auto createInst = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!createInst) return false;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    if (createInst(&ici, nullptr, &inst) != VK_SUCCESS || !inst) return false;
    auto enumDevs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
    auto destroyInst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
    uint32_t count = 0;
    bool ok = enumDevs && enumDevs(inst, &count, nullptr) == VK_SUCCESS && count > 0;
    if (ok && outName && getProps) {
        VkPhysicalDevice dev = VK_NULL_HANDLE;
        uint32_t one = 1;
        if (enumDevs(inst, &one, &dev) == VK_SUCCESS && dev != VK_NULL_HANDLE) {
            VkPhysicalDeviceProperties props{};
            getProps(dev, &props);
            *outName = props.deviceName;
        }
    }
    if (destroyInst) destroyInst(inst, nullptr);
    return ok;
}

static std::string readKgslModel() {
    FILE* fp = std::fopen("/sys/class/kgsl/kgsl-3d0/gpu_model", "r");
    if (!fp) return {};
    char buf[128]{};
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
    std::fclose(fp);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) --n;
    return std::string(buf, n);
}

// SELinux-safe fallback: query the system libvulkan.so physical device name + vendorID.
static std::string querySystemVulkanGpu(uint32_t* outVendorId) {
    if (outVendorId) *outVendorId = 0;
    void* sysVk = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!sysVk) return {};
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(sysVk, "vkGetInstanceProcAddr"));
    std::string name;
    if (gipa) {
        auto createInst = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
        if (createInst) {
            VkApplicationInfo app{};
            app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
            app.apiVersion = VK_API_VERSION_1_1;
            VkInstanceCreateInfo ici{};
            ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
            ici.pApplicationInfo = &app;
            VkInstance inst = VK_NULL_HANDLE;
            if (createInst(&ici, nullptr, &inst) == VK_SUCCESS && inst) {
                auto enumDevs = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
                auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
                auto destroyInst = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
                uint32_t count = 1;
                VkPhysicalDevice dev = VK_NULL_HANDLE;
                if (enumDevs && getProps && enumDevs(inst, &count, &dev) == VK_SUCCESS && count > 0 && dev) {
                    VkPhysicalDeviceProperties props{};
                    getProps(dev, &props);
                    if (outVendorId) *outVendorId = props.vendorID;
                    name = props.deviceName;
                }
                if (destroyInst) destroyInst(inst, nullptr);
            }
        }
    }
    dlclose(sysVk);
    return name;
}

// Matches Qualcomm Adreno 6xx in both sysfs ("Adreno642L", "Adreno650") and Vulkan
// deviceName ("Adreno (TM) 619", "Adreno (TM) 642L"). Older stock 6xx drivers often lack
// BC1-3 compression or crash on DXVK; Adreno 7xx/8xx stock Vulkan 1.3 drivers work best
// natively (with SCALED vertex emulation & keep-DS) and avoid Turnip hangs/slowdowns.
static bool containsCaseInsensitive(const std::string& haystack, const char* needle) {
    if (!needle || !*needle) return false;
    std::string h, n;
    h.reserve(haystack.size());
    for (char c : haystack) h.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    for (const char* p = needle; *p; ++p) n.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
    return h.find(n) != std::string::npos;
}

static std::string getSystemProp(const char* prop) {
    char buf[PROP_VALUE_MAX]{};
    int len = __system_property_get(prop, buf);
    return len > 0 ? std::string(buf, static_cast<size_t>(len)) : std::string();
}

static bool isPanvkDriver(const std::string& drvLib, const char* extName) {
    if (containsCaseInsensitive(drvLib, "panfrost") || containsCaseInsensitive(drvLib, "panvk")) return true;
    if (extName && (containsCaseInsensitive(extName, "panvk") || containsCaseInsensitive(extName, "fristonerr"))) return true;
    return false;
}

static bool isA54Exynos1380Device(const std::string& detectedGpu, uint32_t vendorId) {
    // Restrict strictly to Samsung Galaxy A54 / Exynos 1380 (s5e8835) on ARM Mali
    // so other Mali-G68 SoCs (e.g. Exynos 1280 / Dimensity 1080) are unaffected.
    if (vendorId != 0 && vendorId != 0x13B5) return false;
    const char* props[] = {
        "ro.board.platform",
        "ro.hardware.chipname",
        "ro.soc.model",
        "ro.hardware",
        "ro.product.model",
        "ro.product.vendor.model",
    };
    for (const char* prop : props) {
        std::string val = getSystemProp(prop);
        if (containsCaseInsensitive(val, "s5e8835") ||
            containsCaseInsensitive(val, "exynos1380") ||
            containsCaseInsensitive(val, "exynos 1380") ||
            containsCaseInsensitive(val, "sm-a546")) {
            return true;
        }
    }
    (void)detectedGpu;
    return false;
}
static bool isTurnipAutoGpu(const std::string& raw, uint32_t vendorId) {
    if (vendorId != 0 && vendorId != 0x5143) return false; // 0x5143 = Qualcomm
    std::string lower;
    lower.reserve(raw.size());
    for (char c : raw) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    size_t pos = lower.find("adreno");
    if (pos == std::string::npos) return false;
    pos += 6;
    while (pos < lower.size() && !std::isdigit(static_cast<unsigned char>(lower[pos]))) ++pos;
    if (pos >= lower.size()) return false;
    char series = lower[pos];
    return series == '6';
}
#endif

extern "C" void acLoadCustomVulkanDriver(const char* tempDir) {
#ifdef AC_ADRENOTOOLS
    Dl_info dli{};
    if (!dladdr(reinterpret_cast<const void*>(&acLoadCustomVulkanDriver), &dli) || !dli.dli_fname) return;
    std::string hooks(dli.dli_fname);
    auto slash = hooks.rfind('/');
    if (slash == std::string::npos) return;
    hooks.resize(slash + 1);

    uint32_t vendorId = 0;
    std::string detectedGpu = readKgslModel();
    if (detectedGpu.empty()) detectedGpu = querySystemVulkanGpu(&vendorId);
    if (!detectedGpu.empty()) std::snprintf(g_vk_gpu, sizeof(g_vk_gpu), "%s", detectedGpu.c_str());

    std::string drvDir, drvLib;
    const char* extDir = std::getenv("AC_VK_DRIVER_DIR");
    const char* extLib = std::getenv("AC_VK_DRIVER_LIB");
    const char* extName = std::getenv("AC_VK_DRIVER_NAME");
    bool isCustom = (extDir && *extDir && extLib && *extLib);
    if (isCustom) {
        drvDir = extDir;
        drvLib = extLib;
    } else {
        const char* mode = std::getenv("AC_VK_DRIVER");
        if (!mode || !*mode) mode = "auto";
        if (std::strcmp(mode, "system") == 0) {
            setSummary("Vulkan driver: System (manual, gpu='%s')", detectedGpu.c_str());
            setenv("AC_VSYNC", "1", 0);
            return;
        }
        std::string bundled = hooks + "libvulkan_turnip.so";
        if (access(bundled.c_str(), R_OK) != 0) {
            setSummary("Vulkan driver: System (no bundled Turnip, gpu='%s')", detectedGpu.c_str());
            setenv("AC_VSYNC", "1", 0);
            return;
        }
        if (std::strcmp(mode, "turnip") == 0) {
            drvDir = hooks;
            drvLib = "libvulkan_turnip.so";
        } else {
            if (!isTurnipAutoGpu(detectedGpu, vendorId)) {
                setSummary("Vulkan driver: System (auto, gpu='%s')", detectedGpu.c_str());
                setenv("AC_VSYNC", "1", 0);
                return;
            }
            __android_log_print(ANDROID_LOG_INFO, "ACRecomp",
                "Vulkan driver: auto-selecting bundled Mesa Turnip for '%s'", detectedGpu.c_str());
            drvDir = hooks;
            drvLib = "libvulkan_turnip.so";
        }
    }

    if (!drvDir.empty() && drvDir.back() != '/') drvDir += '/';
bool panvkStrideApplied = false;
    if (isCustom && isPanvkDriver(drvLib, extName) && isA54Exynos1380Device(detectedGpu, vendorId)) {
        const char* cur = std::getenv("PANVK_ATOM_STRIDE");
        if (!cur || !*cur) {
            setenv("PANVK_ATOM_STRIDE", "56", 0);
            panvkStrideApplied = true;
            __android_log_print(ANDROID_LOG_INFO, "ACRecomp",
                "Vulkan driver: set PANVK_ATOM_STRIDE=56 before loading PanVK '%s' on '%s' (platform='%s', model='%s')",
                drvLib.c_str(), detectedGpu.c_str(),
                getSystemProp("ro.board.platform").c_str(), getSystemProp("ro.product.model").c_str());
        } else {
            __android_log_print(ANDROID_LOG_INFO, "ACRecomp",
                "Vulkan driver: keeping existing PANVK_ATOM_STRIDE=%s before loading PanVK '%s'",
                cur, drvLib.c_str());
        }
    }
    void* h = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM,
        tempDir && *tempDir ? tempDir : nullptr, hooks.c_str(), drvDir.c_str(), drvLib.c_str(), nullptr, nullptr);
    if (!h && isCustom) {
        std::string fullPath = drvDir + drvLib;
        h = dlopen(fullPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    }
    if (h) {
        void* fn = dlsym(h, "vkGetInstanceProcAddr");
        std::string devName;
        if (fn && probeVulkanDriverHasAdapter(fn, &devName)) {
            std::string devLower;
            devLower.reserve(devName.size());
            for (char c : devName) devLower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            if (!isCustom && devLower.find("turnip") == std::string::npos) {
                dlclose(h);
                setenv("AC_VSYNC", "1", 0);
                setSummary("Vulkan driver: System fallback (Turnip hook fell back to '%s', gpu='%s')",
                    devName.empty() ? drvLib.c_str() : devName.c_str(), detectedGpu.c_str());
                return;
            }
            dxvkAndroidSetInstanceProcAddr(fn);
            setenv("AC_VSYNC", "0", 0);
            if (isCustom) {
                std::string full = drvDir + drvLib;
                const char* strideEnv = std::getenv("PANVK_ATOM_STRIDE");
                if (panvkStrideApplied || (isPanvkDriver(drvLib, extName) && strideEnv && *strideEnv)) {
                    std::string extra = full + ", PANVK_ATOM_STRIDE=" + (strideEnv ? strideEnv : "");
                    setSummary("Vulkan driver: Custom '%s' (%s, gpu='%s')",
                        (extName && *extName) ? extName : drvLib.c_str(), extra.c_str(), detectedGpu.c_str());
                } else {
                    setSummary("Vulkan driver: Custom '%s' (%s, gpu='%s')",
                        (extName && *extName) ? extName : drvLib.c_str(), full.c_str(), detectedGpu.c_str());
                }
            } else {
                setSummary("Vulkan driver: Mesa Turnip ('%s', gpu='%s')",
                    devName.empty() ? drvLib.c_str() : devName.c_str(), detectedGpu.c_str());
            }
        } else {
            dlclose(h);
            setenv("AC_VSYNC", "1", 0);
            setSummary("Vulkan driver: System fallback (0 adapters for %s, gpu='%s')", drvLib.c_str(), detectedGpu.c_str());
        }
    } else {
        setenv("AC_VSYNC", "1", 0);
        setSummary("Vulkan driver: System fallback (load failed for %s, gpu='%s')", drvLib.c_str(), detectedGpu.c_str());
    }
#else
    (void)tempDir;
#endif
}
