#include <mod/amlmod.h>
#include <mod/logger.h>

#include <android/log.h>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

MYMOD(net.aryan.gtasa.customdircheck, CustomDirCheck, 1.3, AryanPawar)

#ifndef LOG_TAG
#define LOG_TAG "CustomDirCheck"
#endif
#define CC_LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define CC_LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define CC_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

struct DirEntry {
    unsigned int offset;
    unsigned short streamingSize;
    unsigned short archiveSize;
    char name[24];
};

typedef DirEntry* (*FindItem_t)(void* dir, const char* name, unsigned int* outOffset,
                               unsigned short* outStreamSize, unsigned short* outArchiveSize);
typedef void (*RequestSpecialModel_t)(int modelId, const char* name, int flags);

static FindItem_t            org_FindItem = nullptr;
static RequestSpecialModel_t org_RequestSpecialModel = nullptr;

static constexpr const char* kXkiCustomDir =
    "/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/custom";
static constexpr const char* kCustomFailLog =
    "/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/custom/fail.log";
static constexpr const char* kSdcardFallbackLog =
    "/sdcard/custom_fail.log";

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_set<std::string> g_customDffs;
static std::unordered_set<std::string> g_loggedKeys;
static bool g_inited = false;

static bool IsValidPtr(const void* p) {
    uintptr_t v = reinterpret_cast<uintptr_t>(p);
    return v >= 0x1000u;
}

template <typename FnPtr>
static void HookSym(void* sym, FnPtr hookFn, FnPtr* origFn) {
    if (!IsValidPtr(sym)) return;
    void* origVoid = nullptr;
    aml->Hook(sym, reinterpret_cast<void*>(hookFn), &origVoid);
    if (origFn && IsValidPtr(origVoid)) {
        *origFn = reinterpret_cast<FnPtr>(origVoid);
    }
}

static std::string ToLower(const char* s) {
    if (!IsValidPtr(s)) return "";
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

static std::string StripExtLower(const char* name) {
    std::string low = ToLower(name);
    size_t dot = low.find_last_of('.');
    return (dot != std::string::npos) ? low.substr(0, dot) : low;
}

static bool EndsWithDff(const char* name) {
    std::string low = ToLower(name);
    return low.size() >= 4 && low.compare(low.size() - 4, 4, ".dff") == 0;
}

static bool IsDir(const std::string& p) {
    struct stat st {};
    return (stat(p.c_str(), &st) == 0) && S_ISDIR(st.st_mode);
}

static void EnsureCustomDir() {
    if (!IsDir(kXkiCustomDir)) {
        mkdir(kXkiCustomDir, 0777);
    }
}

static void ScanDirForDff(const std::string& dirPath) {
    if (!IsDir(dirPath)) return;
    DIR* d = opendir(dirPath.c_str());
    if (!d) return;

    struct dirent* ent = nullptr;
    while ((ent = readdir(d)) != nullptr) {
        if (!IsValidPtr(ent->d_name) || ent->d_name[0] == '\0' || ent->d_name[0] == '.') continue;
        if (!EndsWithDff(ent->d_name)) continue;
        std::string stem = StripExtLower(ent->d_name);
        if (!stem.empty()) {
            g_customDffs.insert(stem);
        }
    }
    closedir(d);
}

static void WriteCustomLog(const std::string& line) {
    EnsureCustomDir();
    const char* targets[] = { kCustomFailLog, kSdcardFallbackLog };
    for (const char* path : targets) {
        FILE* fp = std::fopen(path, "a");
        if (fp) {
            std::fprintf(fp, "%s\n", line.c_str());
            std::fflush(fp);
            std::fclose(fp);
        }
    }
}

static void RecordModelResult(const char* rawName, const char* sourceTag) {
    if (!IsValidPtr(rawName) || rawName[0] == '\0') return;
    std::string stem = StripExtLower(rawName);
    if (stem.empty()) return;

    pthread_mutex_lock(&g_mutex);
    bool inCustom = (g_customDffs.find(stem) != g_customDffs.end());
    const char* status = inCustom ? "FOUND_IN_CUSTOM" : "MISSING";
    std::string key = stem + "|" + status;

    if (g_loggedKeys.find(key) == g_loggedKeys.end()) {
        g_loggedKeys.insert(key);
        char buf[256];
        std::snprintf(buf, sizeof(buf), "%s.dff | %s | %s",
                      stem.c_str(), status, sourceTag ? sourceTag : "FindItem");
        WriteCustomLog(buf);
        CC_LOGW("%s", buf);
    }
    pthread_mutex_unlock(&g_mutex);
}

static void EnsureInit(bool hasFindItem, bool hasReqSpecial) {
    if (g_inited) return;
    pthread_mutex_lock(&g_mutex);
    if (!g_inited) {
        EnsureCustomDir();

        // Scan other folders first, and scan XkiLoader custom/ directory LAST
        const std::vector<std::string> searchOrder = {
            "/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/modloader",
            "/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/other",
            "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/modloader",
            "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/other",
            "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/custom",
            kXkiCustomDir
        };

        for (const auto& dir : searchOrder) {
            ScanDirForDff(dir);
        }

        WriteCustomLog("=== CustomDirCheck v1.3 Started ===");
        char infoBuf[256];
        std::snprintf(infoBuf, sizeof(infoBuf),
                      "# Indexed .dff count: %zu | symFindItem=%d | symReqSpecial=%d",
                      g_customDffs.size(), hasFindItem ? 1 : 0, hasReqSpecial ? 1 : 0);
        WriteCustomLog(infoBuf);
        CC_LOGI("%s", infoBuf);
        g_inited = true;
    }
    pthread_mutex_unlock(&g_mutex);
}

static DirEntry* Hook_FindItem(void* dir, const char* name, unsigned int* outOffset,
                               unsigned short* outStreamSize, unsigned short* outArchiveSize) {
    EnsureInit(true, org_RequestSpecialModel != nullptr);
    DirEntry* res = org_FindItem ? org_FindItem(dir, name, outOffset, outStreamSize, outArchiveSize) : nullptr;
    if (!res && IsValidPtr(name) && name[0] != '\0' && EndsWithDff(name)) {
        RecordModelResult(name, "FindItem");
    }
    return res;
}

static void Hook_RequestSpecialModel(int modelId, const char* name, int flags) {
    EnsureInit(org_FindItem != nullptr, true);
    if (org_RequestSpecialModel) {
        org_RequestSpecialModel(modelId, name, flags);
    }
    if (IsValidPtr(name) && name[0] != '\0') {
        RecordModelResult(name, "RequestSpecialModel");
    }
}

extern "C" void OnModLoad() {
    logger->SetTag(LOG_TAG);
    void* hGTASA = dlopen("libGTASA.so", RTLD_LAZY);
    if (!hGTASA) {
        WriteCustomLog("# ERROR: dlopen(libGTASA.so) returned NULL");
        CC_LOGE("dlopen libGTASA.so failed");
        return;
    }

    void* symFindItem = dlsym(hGTASA, "_ZN10CDirectory8FindItemEPKcPjPtS2_");
    if (!symFindItem) {
        symFindItem = dlsym(hGTASA, "_ZN10CDirectory8FindItemEPKcPjPsS2_");
    }
    void* symReqSpecial = dlsym(hGTASA, "_ZN10CStreaming19RequestSpecialModelEiPKci");

    if (IsValidPtr(symFindItem)) {
        HookSym(symFindItem, Hook_FindItem, &org_FindItem);
    }
    if (IsValidPtr(symReqSpecial)) {
        HookSym(symReqSpecial, Hook_RequestSpecialModel, &org_RequestSpecialModel);
    }

    EnsureInit(IsValidPtr(symFindItem), IsValidPtr(symReqSpecial));
}
