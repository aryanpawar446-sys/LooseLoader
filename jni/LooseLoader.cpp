#include <mod/amlmod.h>
#include <mod/logger.h>

#include <android/log.h>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

MYMOD(net.aryan.gtasa.customdircheck, CustomDirCheck, 1.5, AryanPawar)

#ifndef LOG_TAG
#define LOG_TAG "CustomDirCheck"
#endif
#define CC_LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define CC_LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

struct DirEntry {
    unsigned int offset;
    unsigned short streamingSize;
    unsigned short archiveSize;
    char name[24];
};

typedef DirEntry* (*FindItem_t)(void* dir, const char* name, unsigned int* outOffset,
                               unsigned short* outStreamSize, unsigned short* outArchiveSize);
typedef void (*RequestSpecialModel_t)(int modelId, const char* name, int flags);
typedef void (*RequestModel_t)(int modelId, int flags);

static FindItem_t            org_FindItem = nullptr;
static RequestSpecialModel_t org_RequestSpecialModel = nullptr;
static RequestModel_t        org_RequestModel = nullptr;

static constexpr const char* kFallbackModel = "bfyri";
static constexpr const char* kCustomDir =
    "/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/custom";
static constexpr const char* kCustomLog =
    "/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/custom/missing_models.log";
static constexpr const char* kSdcardLog =
    "/sdcard/missing_models.log";

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static std::unordered_set<std::string> g_knownFiles;
static std::unordered_set<std::string> g_logged;
static bool g_scanned = false;

static bool IsSafeStr(const char* s) {
    uintptr_t addr = reinterpret_cast<uintptr_t>(s);
    if (addr < 0x1000u) return false;
    for (int i = 0; i < 64; ++i) {
        char c = s[i];
        if (c == '\0') return true;
        if (static_cast<unsigned char>(c) < 32 || static_cast<unsigned char>(c) > 126) return false;
    }
    return false;
}

template <typename FnPtr>
static void HookSym(void* sym, FnPtr hookFn, FnPtr* origFn) {
    if (reinterpret_cast<uintptr_t>(sym) < 0x1000u) return;
    void* origVoid = nullptr;
    aml->Hook(sym, reinterpret_cast<void*>(hookFn), &origVoid);
    if (origFn && reinterpret_cast<uintptr_t>(origVoid) >= 0x1000u) {
        *origFn = reinterpret_cast<FnPtr>(origVoid);
    }
}

static std::string LowerStem(const char* name) {
    std::string s(name);
    size_t dot = s.find_last_of('.');
    if (dot != std::string::npos) s = s.substr(0, dot);
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

static bool IsDffName(const char* name) {
    std::string low(name);
    for (char& ch : low) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return low.size() >= 4 && low.compare(low.size() - 4, 4, ".dff") == 0;
}

static void AppendRawFile(const char* path, const char* text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        size_t len = std::strlen(text);
        size_t off = 0;
        while (off < len) {
            ssize_t w = write(fd, text + off, len - off);
            if (w <= 0) break;
            off += static_cast<size_t>(w);
        }
        fsync(fd);
        close(fd);
    }
}

static void LogImmediate(const char* msg) {
    mkdir(kCustomDir, 0777);
    AppendRawFile(kCustomLog, msg);
    AppendRawFile(kSdcardLog, msg);
    CC_LOGW("%s", msg);
}

static void ScanDirsOnce() {
    if (g_scanned) return;
    const char* dirs[] = {
        "/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/modloader",
        "/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files/other",
        "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/modloader",
        "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/other",
        "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/custom",
        kCustomDir // Last directory scanned
    };

    for (const char* dpath : dirs) {
        DIR* d = opendir(dpath);
        if (!d) continue;
        struct dirent* ent = nullptr;
        while ((ent = readdir(d)) != nullptr) {
            if (!IsSafeStr(ent->d_name) || ent->d_name[0] == '.') continue;
            if (!IsDffName(ent->d_name)) continue;
            g_knownFiles.insert(LowerStem(ent->d_name));
        }
        closedir(d);
    }
    g_scanned = true;
}

static void RecordMissing(const char* name, const char* tag, bool usedFallback) {
    if (!IsSafeStr(name) || name[0] == '\0') return;
    std::string stem = LowerStem(name);
    if (stem.empty()) return;

    pthread_mutex_lock(&g_mutex);
    ScanDirsOnce();
    if (g_knownFiles.find(stem) == g_knownFiles.end()) {
        std::string key = stem + "|" + tag;
        if (g_logged.find(key) == g_logged.end()) {
            g_logged.insert(key);
            char line[256];
            std::snprintf(line, sizeof(line), "MISSING: %s.dff | via=%s | fallback=%s\n",
                          stem.c_str(), tag, usedFallback ? kFallbackModel : "none");
            LogImmediate(line);
        }
    }
    pthread_mutex_unlock(&g_mutex);
}

static DirEntry* Hook_FindItem(void* dir, const char* name, unsigned int* outOffset,
                               unsigned short* outStreamSize, unsigned short* outArchiveSize) {
    DirEntry* res = org_FindItem ? org_FindItem(dir, name, outOffset, outStreamSize, outArchiveSize) : nullptr;
    if (!res && IsSafeStr(name) && IsDffName(name)) {
        RecordMissing(name, "FindItem", false);
    }
    return res;
}

static void Hook_RequestSpecialModel(int modelId, const char* name, int flags) {
    bool valid = IsSafeStr(name) && name[0] != '\0';
    if (!valid) {
        LogImmediate("MISSING: <null/invalid special model> | via=RequestSpecialModel | fallback=bfyri\n");
        if (org_RequestSpecialModel) {
            org_RequestSpecialModel(modelId, kFallbackModel, flags);
        }
        return;
    }

    pthread_mutex_lock(&g_mutex);
    ScanDirsOnce();
    bool inLoose = (g_knownFiles.find(LowerStem(name)) != g_knownFiles.end());
    pthread_mutex_unlock(&g_mutex);

    if (!inLoose) {
        RecordMissing(name, "RequestSpecialModel", true);
        if (org_RequestSpecialModel) {
            org_RequestSpecialModel(modelId, kFallbackModel, flags);
        }
        return;
    }

    if (org_RequestSpecialModel) {
        org_RequestSpecialModel(modelId, name, flags);
    }
}

static void Hook_RequestModel(int modelId, int flags) {
    if (modelId < 0) {
        char line[160];
        std::snprintf(line, sizeof(line), "INVALID_MODEL_ID: %d | via=RequestModel\n", modelId);
        pthread_mutex_lock(&g_mutex);
        LogImmediate(line);
        pthread_mutex_unlock(&g_mutex);
        return;
    }
    if (org_RequestModel) {
        org_RequestModel(modelId, flags);
    }
}

extern "C" void OnModLoad() {
    logger->SetTag(LOG_TAG);
    pthread_mutex_lock(&g_mutex);
    LogImmediate("=== CustomDirCheck v1.5 Loaded (fallback=bfyri) ===\n");
    pthread_mutex_unlock(&g_mutex);

    void* hGTASA = dlopen("libGTASA.so", RTLD_LAZY);
    if (reinterpret_cast<uintptr_t>(hGTASA) < 0x1000u) {
        LogImmediate("ERROR: dlopen libGTASA.so failed\n");
        return;
    }

    void* symFindItem = dlsym(hGTASA, "_ZN10CDirectory8FindItemEPKcPjPtS2_");
    if (!symFindItem) symFindItem = dlsym(hGTASA, "_ZN10CDirectory8FindItemEPKcPjPsS2_");
    void* symReqSpecial = dlsym(hGTASA, "_ZN10CStreaming19RequestSpecialModelEiPKci");
    void* symReqModel = dlsym(hGTASA, "_ZN10CStreaming12RequestModelEii");

    HookSym(symFindItem, Hook_FindItem, &org_FindItem);
    HookSym(symReqSpecial, Hook_RequestSpecialModel, &org_RequestSpecialModel);
    HookSym(symReqModel, Hook_RequestModel, &org_RequestModel);
}
