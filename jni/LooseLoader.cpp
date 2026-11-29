#include <mod/amlmod.h>
#include <mod/logger.h>

#include <android/log.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

MYMOD(net.aryan.gtasa.looseloader, LooseLoader, 1.0, AryanPawar)

#ifndef LOG_TAG
#define LOG_TAG "LooseLoader"
#endif
#define LL_LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LL_LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LL_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

struct DirEntry {
    unsigned int offset;       // In 2048-byte sectors
    unsigned short streamingSize;// In 2048-byte sectors (0 => not in IMG)
    unsigned short archiveSize;  // In 2048-byte sectors
    char name[24];
};
static_assert(sizeof(DirEntry) == 32, "DirEntry must be 32 bytes");

struct FileImage {
    unsigned int m_nOffset;
    unsigned int m_nSize;
};

struct VirtualFile {
    std::string stemLower;
    std::string hostPath;
    int fd;
    size_t fileSize;
    unsigned int virtSectorStart;
    unsigned int virtSectorCount;
    unsigned int imgHandle;
};

// GTA SA Android v2.00 (armeabi-v7a) streaming structs & symbols
constexpr unsigned int STREAM_HANDLE_FLAG = 0x80000000u;
constexpr unsigned int VIRT_HANDLE_BASE   = 0x80001000u;
constexpr unsigned int VIRT_SECTOR_BASE   = 0x07F00000u; // ~260 GB sector space (avoids real IMG collision)

static pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
static std::vector<VirtualFile> g_virtFiles;
static std::vector<std::string> g_loggedMisses;
static std::string g_baseDir;
static std::string g_failLogPath;
static bool g_initialized = false;

static unsigned int* g_ms_nNoOfFiles = nullptr;
static FileImage*    g_ms_pFileImages = nullptr;
static unsigned int* g_ms_nNumStreamHandles = nullptr;
static unsigned int* g_ms_pStreamHandles = nullptr;

// Function pointer typedefs
typedef DirEntry* (*FindItem_t)(void* dir, const char* name, unsigned int* outOffset, unsigned short* outStreamSize, unsigned short* outArchiveSize);
typedef void (*RequestSpecialModel_t)(int modelId, const char* name, int flags);
typedef bool (*CdStreamRead_t)(int channel, void* buffer, unsigned int sectorOffset, unsigned int sectorCount);
typedef int (*CdStreamGetStatus_t)(int channel);

static FindItem_t            org_FindItem = nullptr;
static RequestSpecialModel_t org_RequestSpecialModel = nullptr;
static CdStreamRead_t          org_CdStreamRead = nullptr;
static CdStreamGetStatus_t     org_CdStreamGetStatus = nullptr;

static std::string ToLowerStr(const char* s) {
    if (!s) return "";
    std::string out(s);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

static std::string StripExtLower(const char* filename) {
    std::string lower = ToLowerStr(filename);
    size_t dot = lower.find_last_of('.');
    if (dot != std::string::npos) {
        return lower.substr(0, dot);
    }
    return lower;
}

static bool HasDffExt(const char* filename) {
    std::string lower = ToLowerStr(filename);
    if (lower.size() < 4) return false;
    return lower.compare(lower.size() - 4, 4, ".dff") == 0;
}

static bool FileExists(const std::string& path) {
    struct stat st {};
    return (stat(path.c_str(), &st) == 0) && S_ISREG(st.st_mode);
}

static bool DirExists(const std::string& path) {
    struct stat st {};
    return (stat(path.c_str(), &st) == 0) && S_ISDIR(st.st_mode);
}

static void EnsureDir(const std::string& path) {
    if (!DirExists(path)) {
        mkdir(path.c_str(), 0777);
    }
}

static void AppendFailLog(const char* modelName, const char* reason) {
    if (!modelName || modelName[0] == '\0') return;
    std::string lower = ToLowerStr(modelName);

    pthread_mutex_lock(&g_mutex);
    for (const auto& prev : g_loggedMisses) {
        if (prev == lower) {
            pthread_mutex_unlock(&g_mutex);
            return;
        }
    }
    g_loggedMisses.push_back(lower);

    if (!g_failLogPath.empty()) {
        FILE* fp = std::fopen(g_failLogPath.c_str(), "a");
        if (fp) {
            std::fprintf(fp, "%s.dff | %s\n", lower.c_str(), reason ? reason : "not found");
            std::fflush(fp);
            std::fclose(fp);
        }
    }
    pthread_mutex_unlock(&g_mutex);

    LL_LOGW("FAIL.LOG -> %s.dff (%s)", lower.c_str(), reason ? reason : "not found");
}

static VirtualFile* FindVirtualByStem(const char* name) {
    if (!name || name[0] == '\0') return nullptr;
    std::string stem = StripExtLower(name);
    for (auto& vf : g_virtFiles) {
        if (vf.stemLower == stem) {
            return &vf;
        }
    }
    return nullptr;
}

static VirtualFile* FindVirtualBySector(unsigned int sectorOffset, unsigned int sectorCount) {
    for (auto& vf : g_virtFiles) {
        unsigned int endSec = vf.virtSectorStart + vf.virtSectorCount;
        if (sectorOffset >= vf.virtSectorStart && sectorOffset < endSec) {
            (void)sectorCount;
            return &vf;
        }
    }
    return nullptr;
}

static void ScanLooseFolder(const std::string& folderPath) {
    if (!DirExists(folderPath)) return;
    DIR* dir = opendir(folderPath.c_str());
    if (!dir) return;

    unsigned int nextSector = VIRT_SECTOR_BASE;
    unsigned int nextHandle = VIRT_HANDLE_BASE;

    struct dirent* ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        if (!HasDffExt(ent->d_name)) continue;

        std::string fullPath = folderPath + "/" + ent->d_name;
        struct stat st {};
        if (stat(fullPath.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
            continue;
        }

        int fd = open(fullPath.c_str(), O_RDONLY);
        if (fd < 0) {
            LL_LOGW("Could not open loose DFF: %s", fullPath.c_str());
            continue;
        }

        std::string stem = StripExtLower(ent->d_name);
        // Avoid duplicate if same stem already added
        bool duplicate = false;
        for (const auto& existing : g_virtFiles) {
            if (existing.stemLower == stem) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            close(fd);
            continue;
        }

        size_t fsize = static_cast<size_t>(st.st_size);
        unsigned int secCount = static_cast<unsigned int>((fsize + 2047u) / 2048u);
        if (secCount == 0) secCount = 1u;

        VirtualFile vf;
        vf.stemLower = stem;
        vf.hostPath = fullPath;
        vf.fd = fd;
        vf.fileSize = fsize;
        vf.virtSectorStart = nextSector;
        vf.virtSectorCount = secCount;
        vf.imgHandle = nextHandle;

        nextSector += secCount + 4u;
        nextHandle++;

        g_virtFiles.push_back(vf);
        LL_LOGI("Registered loose DFF: %s.dff -> sec=%u (%zu bytes)",
                vf.stemLower.c_str(), vf.virtSectorStart, vf.fileSize);
    }
    closedir(dir);
}

static void RegisterVirtualInStreaming(VirtualFile& vf) {
    if (!g_ms_nNoOfFiles || !g_ms_pFileImages || !g_ms_nNumStreamHandles || !g_ms_pStreamHandles) {
        return;
    }

    unsigned int nFiles = *g_ms_nNoOfFiles;
    if (nFiles == 0 || nFiles >= 65535u) return;

    unsigned int slotIdx = nFiles;
    // Reuse slot if already registered
    if (g_ms_pFileImages[slotIdx - 1].m_nOffset == vf.virtSectorStart) {
        return;
    }

    g_ms_pFileImages[slotIdx].m_nOffset = vf.virtSectorStart;
    g_ms_pFileImages[slotIdx].m_nSize   = vf.virtSectorCount;
    *g_ms_nNoOfFiles = nFiles + 1u;

    unsigned int hIdx = *g_ms_nNumStreamHandles;
    if (hIdx < 2048u) {
        g_ms_pStreamHandles[hIdx] = vf.imgHandle;
        *g_ms_nNumStreamHandles = hIdx + 1u;
    }
}

static void DetectGameBaseDir() {
    const char* candidates[] = {
        "/storage/emulated/0/Android_unprotected/data/com.rockstargames.gtasa/files",
        "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files",
        "/sdcard/Android_unprotected/data/com.rockstargames.gtasa/files",
        "/sdcard/Android/data/com.rockstargames.gtasa/files"
    };

    for (const char* c : candidates) {
        if (DirExists(c)) {
            g_baseDir = c;
            break;
        }
    }
    if (g_baseDir.empty()) {
        g_baseDir = "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files";
    }

    g_failLogPath = g_baseDir + "/fail.log";
}

static void EnsureInitialized() {
    if (g_initialized) return;
    pthread_mutex_lock(&g_mutex);
    if (!g_initialized) {
        DetectGameBaseDir();

        // Priority scan order: modloader/ first, then other/
        std::string modloaderDir = g_baseDir + "/modloader";
        std::string otherDir     = g_baseDir + "/other";

        ScanLooseFolder(modloaderDir);
        ScanLooseFolder(otherDir);

        // Also check parent com.rockstargames.gtasa/modloader if present
        size_t pos = g_baseDir.rfind("/files");
        if (pos != std::string::npos) {
            std::string pkgRoot = g_baseDir.substr(0, pos);
            ScanLooseFolder(pkgRoot + "/modloader");
            ScanLooseFolder(pkgRoot + "/other");
        }

        // Write/reset header on init
        FILE* fp = std::fopen(g_failLogPath.c_str(), "w");
        if (fp) {
            std::fprintf(fp, "# LooseLoader Missing Model Log (Base: %s)\n", g_baseDir.c_str());
            std::fprintf(fp, "# Loaded loose DFF count at start: %zu\n\n", g_virtFiles.size());
            std::fclose(fp);
        }

        LL_LOGI("Initialized. Base=%s | Loose DFFs=%zu | Log=%s",
                g_baseDir.c_str(), g_virtFiles.size(), g_failLogPath.c_str());
        g_initialized = true;
    }
    pthread_mutex_unlock(&g_mutex);
}

// Hook 1: CDirectory::FindItem
static DirEntry* Hook_FindItem(void* dir, const char* name, unsigned int* outOffset,
                               unsigned short* outStreamSize, unsigned short* outArchiveSize) {
    EnsureInitialized();

    DirEntry* res = org_FindItem ? org_FindItem(dir, name, outOffset, outStreamSize, outArchiveSize) : nullptr;
    if (res) {
        return res;
    }

    if (name && name[0] != '\0') {
        pthread_mutex_lock(&g_mutex);
        VirtualFile* vf = FindVirtualByStem(name);
        if (vf) {
            RegisterVirtualInStreaming(*vf);
            if (outOffset)      *outOffset = vf->virtSectorStart;
            if (outStreamSize)  *outStreamSize = static_cast<unsigned short>(vf->virtSectorCount > 0xFFFFu ? 0xFFFFu : vf->virtSectorCount);
            if (outArchiveSize) *outArchiveSize = static_cast<unsigned short>(vf->virtSectorCount > 0xFFFFu ? 0xFFFFu : vf->virtSectorCount);
            pthread_mutex_unlock(&g_mutex);

            LL_LOGI("Served '%s' from loose file: %s", name, vf->hostPath.c_str());
            return reinterpret_cast<DirEntry*>(0x1); // Non-null sentinel indicating entry found
        }
        pthread_mutex_unlock(&g_mutex);

        if (HasDffExt(name)) {
            AppendFailLog(name, "not in IMG, modloader/, or other/");
        }
    }

    return nullptr;
}

// Hook 2: CStreaming::RequestSpecialModel (catches missing special/mission characters)
static void Hook_RequestSpecialModel(int modelId, const char* name, int flags) {
    EnsureInitialized();

    if (org_RequestSpecialModel) {
        org_RequestSpecialModel(modelId, name, flags);
    }

    if (name && name[0] != '\0') {
        pthread_mutex_lock(&g_mutex);
        VirtualFile* vf = FindVirtualByStem(name);
        pthread_mutex_unlock(&g_mutex);

        if (!vf) {
            AppendFailLog(name, "special model missing in IMG, modloader/, or other/");
        }
    }
}

// Hook 3: CdStreamRead (reads actual bytes from loose .dff file instead of IMG archive)
static bool Hook_CdStreamRead(int channel, void* buffer, unsigned int sectorOffset, unsigned int sectorCount) {
    if (buffer && sectorCount > 0) {
        pthread_mutex_lock(&g_mutex);
        VirtualFile* vf = FindVirtualBySector(sectorOffset, sectorCount);
        if (vf && vf->fd >= 0) {
            size_t relOffset = static_cast<size_t>(sectorOffset - vf->virtSectorStart) * 2048u;
            size_t reqBytes  = static_cast<size_t>(sectorCount) * 2048u;

            std::memset(buffer, 0, reqBytes);

            if (relOffset < vf->fileSize) {
                size_t avail = vf->fileSize - relOffset;
                size_t toRead = (reqBytes < avail) ? reqBytes : avail;

                off_t seekPos = lseek(vf->fd, static_cast<off_t>(relOffset), SEEK_SET);
                if (seekPos >= 0) {
                    size_t done = 0;
                    unsigned char* dst = static_cast<unsigned char*>(buffer);
                    while (done < toRead) {
                        ssize_t r = read(vf->fd, dst + done, toRead - done);
                        if (r <= 0) break;
                        done += static_cast<size_t>(r);
                    }
                }
            }
            pthread_mutex_unlock(&g_mutex);
            return true;
        }
        pthread_mutex_unlock(&g_mutex);
    }

    return org_CdStreamRead ? org_CdStreamRead(channel, buffer, sectorOffset, sectorCount) : false;
}

// Hook 4: CdStreamGetStatus (returns 0 = ready/complete for virtual sector reads)
static int Hook_CdStreamGetStatus(int channel) {
    (void)channel;
    if (org_CdStreamGetStatus) {
        return org_CdStreamGetStatus(channel);
    }
    return 0;
}

extern "C" void OnModLoad() {
    logger->SetTag(LOG_TAG);
    LL_LOGI("Loading LooseLoader plugin...");

    void* hGTASA = dlopen("libGTASA.so", RTLD_LAZY);
    if (!hGTASA) {
        LL_LOGE("Failed to open libGTASA.so!");
        return;
    }

    // Resolve streaming tables (GTA SA Android v2.00 mangled / standard symbols)
    g_ms_nNoOfFiles       = reinterpret_cast<unsigned int*>(dlsym(hGTASA, "_ZN10CStreaming12ms_nNoOfFilesE"));
    g_ms_pFileImages      = reinterpret_cast<FileImage*>(dlsym(hGTASA, "_ZN10CStreaming13ms_pFileImagesE"));
    g_ms_nNumStreamHandles= reinterpret_cast<unsigned int*>(dlsym(hGTASA, "_ZN10CStreaming18ms_nNumStreamHandlesE"));
    g_ms_pStreamHandles   = reinterpret_cast<unsigned int*>(dlsym(hGTASA, "_ZN10CStreaming15ms_pStreamHandlesE"));

    void* symFindItem = dlsym(hGTASA, "_ZN10CDirectory8FindItemEPKcPjPtS2_");
    if (!symFindItem) {
        symFindItem = dlsym(hGTASA, "_ZN10CDirectory8FindItemEPKcPjPsS2_");
    }

    void* symReqSpecial = dlsym(hGTASA, "_ZN10CStreaming19RequestSpecialModelEiPKci");
    void* symCdRead     = dlsym(hGTASA, "_Z12CdStreamReadjPvjj");
    void* symCdStatus   = dlsym(hGTASA, "_Z17CdStreamGetStatusj");

    if (symFindItem) {
        aml->Hook((uintptr_t)symFindItem, (uintptr_t)Hook_FindItem, (uintptr_t*)&org_FindItem);
        LL_LOGI("Hooked CDirectory::FindItem");
    } else {
        LL_LOGW("CDirectory::FindItem symbol not found");
    }

    if (symReqSpecial) {
        aml->Hook((uintptr_t)symReqSpecial, (uintptr_t)Hook_RequestSpecialModel, (uintptr_t*)&org_RequestSpecialModel);
        LL_LOGI("Hooked CStreaming::RequestSpecialModel");
    } else {
        LL_LOGW("CStreaming::RequestSpecialModel symbol not found");
    }

    if (symCdRead && g_ms_nNoOfFiles && g_ms_pFileImages && g_ms_nNumStreamHandles && g_ms_pStreamHandles) {
        aml->Hook((uintptr_t)symCdRead, (uintptr_t)Hook_CdStreamRead, (uintptr_t*)&org_CdStreamRead);
        LL_LOGI("Hooked CdStreamRead + virtual streaming table ready");
    } else {
        LL_LOGW("CdStreamRead or streaming tables missing (fail.log & special hook still active)");
    }

    if (symCdStatus) {
        aml->Hook((uintptr_t)symCdStatus, (uintptr_t)Hook_CdStreamGetStatus, (uintptr_t*)&org_CdStreamGetStatus);
    }

    EnsureInitialized();
}
