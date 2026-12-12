// nn::fs at the API level, on host files. The game imports these by name (main), so no fsp-srv IPC is involved:
//   rom:   -> the game's RomFS read in place from the player's NSP (game_image.h), else private/extract/romfs
//   save:  -> private/user/save/<mount>
//   cache: -> private/user/cache<index>
#include <cctype>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#include <nx/runtime.h>

#include "game_image.h"
#include "platform.h"
#include "users.h"

namespace fs = std::filesystem;

namespace nx {

namespace {

// NX_TRACE_FS=1: every file the game opens (and the ones it looks for and does not find).
bool trace_fs() {
    static const bool on = g_trace || std::getenv("NX_TRACE_FS") != nullptr;
    return on;
}

// The last opens, newest last: a crash report that says what was being loaded (log_recent_files, read by the crash
// handlers; try_lock there, a handler must not wait for a thread that holds the lock).
constexpr size_t kRecentOps = 24;
std::mutex g_recent_lock;
struct RecentOp {
    int64_t thread = 0;
    uint64_t seq = 0;
    char text[200] = {0};
} g_recent[kRecentOps];
uint64_t g_recent_seq = 0;

void note_open(const char* what, const std::string& guest_path, const char* result) {
    std::lock_guard lk(g_recent_lock);
    RecentOp& r = g_recent[g_recent_seq % kRecentOps];
    r.thread = plat::current_thread_id();
    r.seq = ++g_recent_seq;
    std::snprintf(r.text, sizeof r.text, "%s %s: %s", what, guest_path.c_str(), result);
}

constexpr uint32_t kOk = 0;
constexpr uint32_t kPathNotFound = 0x202;       // fs 1
constexpr uint32_t kPathAlreadyExists = 0x402;  // fs 2
constexpr uint32_t kTargetNotFound = 0x2EE202;  // fs 6001-ish: generic "not mounted"

std::recursive_mutex g_fs;
std::map<std::string, fs::path> g_mounts;
// Open files: shared so a read in progress survives a close from another thread. Reads run outside g_fs (which
// only guards the tables): one global lock made every streaming thread (Bink animations, FMOD banks) wait behind
// any big read, felt as hitches.
struct File {
    FILE* f;
    std::string path;
    const nxi::GameImage::Entry* entry = nullptr;  // a RomFS file of the game image (f is null)
    const std::string* virt = nullptr;             // an in-memory virtual file (add_virtual_file; f is null)
    bool is_all_useu = false;
    File(FILE* file, std::string p) : f(file), path(std::move(p)) {}
    File(const nxi::GameImage::Entry* e, std::string p) : f(nullptr), path(std::move(p)), entry(e) {}
    File(const std::string* v, std::string p) : f(nullptr), path(std::move(p)), virt(v) {}
    File(const File&) = delete;  // owns the FILE: one instance only
    File& operator=(const File&) = delete;
    ~File() {
        if (f) std::fclose(f);
    }
};
std::map<uint64_t, std::shared_ptr<File>> g_files;

// Files the runtime adds or replaces (mods): key = path under the mount point, '/' separated, lower case.
std::map<std::string, std::string> g_virtual;

std::string virtual_key(const fs::path& p) {
    auto g = p.lexically_normal().generic_u8string();
    std::string s(g.begin(), g.end());
    for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string utf8(const fs::path& p) {
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

// The virtual file whose key matches the path or whose key the path ends with, or nullptr.
const std::string* find_virtual_str(const std::string& path_str) {
    if (g_virtual.empty() || path_str.empty()) return nullptr;
    std::string k = virtual_key(fs::u8path(path_str));
    for (const auto& [key, data] : g_virtual) {
        if (k == key) return &data;
        if (k.size() > key.size() && k.compare(k.size() - key.size(), key.size(), key) == 0) {
            char prev = k[k.size() - key.size() - 1];
            if (prev == '/' || prev == '\\' || prev == ':') return &data;
        }
    }
    return nullptr;
}

const std::string* find_virtual(const fs::path& resolved) {
    if (resolved.empty()) return nullptr;
    return find_virtual_str(utf8(resolved));
}
struct Dir {
    std::vector<fs::directory_entry> entries;
    std::vector<std::pair<std::string, nxi::GameImage::Entry>> image;  // a folder of the game image's RomFS
    bool from_image = false;
    size_t pos = 0;
    size_t count() const { return from_image ? image.size() : entries.size(); }
};
std::map<uint64_t, Dir> g_dirs;
uint64_t g_next = 1;

fs::path data_root() { return fs::u8path(plat::data_root()); }

std::string cstr(uint64_t p) { return p ? std::string(reinterpret_cast<const char*>(p)) : std::string(); }

// Mounts served from the game image (the RomFS read in place). They keep a host folder in g_mounts too, only so the
// runtime's virtual files (add_virtual_file) still match their paths.
std::map<std::string, bool> g_image_mounts;
fs::path mod_file(const std::string& rel);

// "mount:/a/b" -> host path; empty when the mount is unknown.
fs::path resolve(const std::string& guest) {
    auto colon = guest.find(':');
    if (colon == std::string::npos) return {};
    std::string m = guest.substr(0, colon);
    auto it = g_mounts.find(m);
    if (it == g_mounts.end()) return {};
    std::string rest = guest.substr(colon + 1);
    while (!rest.empty() && (rest[0] == '/' || rest[0] == '\\')) rest.erase(0, 1);
    if (m == "rom" || g_image_mounts.count(m)) {
        if (fs::path mp = mod_file(rest); !mp.empty()) return mp;
    }
    return it->second / fs::u8path(rest);
}

void mount(const std::string& name, const fs::path& p) {
    fs::create_directories(p);
    g_mounts[name] = p;
    log("fs: mounted %s: -> %s", name.c_str(), p.string().c_str());
}

// The RomFS path of `guest` when its mount is served from the game image.
bool image_rel(const std::string& guest, std::string& rel) {
    auto colon = guest.find(':');
    if (colon == std::string::npos || !g_image_mounts.count(guest.substr(0, colon))) return false;
    rel = game_image_path(guest.substr(colon + 1));
    return true;
}

// ---- mods (LayeredFS style) -----------------------------------------------------------------------------------
// <data folder>/mods/<ModName>/romfs/<same path as in the game's RomFS>. A file there replaces the game's file of the
// same path (or adds one). Folders whose name starts with '.' or '_' are ignored (rename to _Name to disable a mod).
// Mods apply in alphabetical order; the last one wins. Paths are case sensitive on Android: copy the game's case.
// Callers hold g_fs.
std::vector<fs::path> g_mod_roots;  // low priority first
const nxi::GameImage::Entry kModDir{0, 0, true};

fs::path find_case_insensitive(const fs::path& base, const std::string& rel) {
    fs::path current = base;
    size_t start = 0;
    std::error_code ec;
    while (start < rel.size()) {
        size_t next = rel.find('/', start);
        std::string part = (next == std::string::npos) ? rel.substr(start) : rel.substr(start, next - start);
        start = (next == std::string::npos) ? rel.size() : next + 1;
        if (part.empty()) continue;

        fs::path direct = current / fs::u8path(part);
        if (fs::exists(direct, ec)) {
            current = direct;
            continue;
        }
        bool found = false;
        if (fs::is_directory(current, ec)) {
            for (auto& entry : fs::directory_iterator(current, ec)) {
                auto name_u8 = entry.path().filename().u8string();
                std::string name(name_u8.begin(), name_u8.end());
                if (name.size() == part.size()) {
                    bool match = true;
                    for (size_t i = 0; i < name.size(); i++) {
                        if (std::tolower(static_cast<unsigned char>(name[i])) !=
                            std::tolower(static_cast<unsigned char>(part[i]))) {
                            match = false;
                            break;
                        }
                    }
                    if (match) {
                        current = entry.path();
                        found = true;
                        break;
                    }
                }
            }
        }
        if (!found) return {};
    }
    return current;
}

void scan_mods() {
    g_mod_roots.clear();
    std::error_code ec;
    fs::path root = data_root() / "mods";
    std::vector<fs::path> found;

    // Check direct mods/romfs (Atmosphere layout dropped directly into mods/)
    if (fs::is_directory(root / "romfs", ec)) {
        found.push_back(root / "romfs");
    }

    // Check atmosphere/contents/<title_id>/romfs
    fs::path atmos = data_root() / "atmosphere" / "contents";
    if (fs::is_directory(atmos, ec)) {
        for (auto& e : fs::directory_iterator(atmos, ec)) {
            if (e.is_directory(ec) && fs::is_directory(e.path() / "romfs", ec))
                found.push_back(e.path() / "romfs");
        }
    }

    // Check mods/<ModName>...
    if (fs::is_directory(root, ec)) {
        for (auto& e : fs::directory_iterator(root, ec)) {
            if (!e.is_directory(ec)) continue;
            auto u8 = e.path().filename().u8string();
            std::string name(u8.begin(), u8.end());
            if (name.empty() || name[0] == '.' || name[0] == '_') continue;
            if (name == "romfs" || name == "exefs") continue;
            if (fs::is_directory(e.path() / "romfs", ec)) {
                found.push_back(e.path() / "romfs");
            } else if (fs::is_directory(e.path() / "CPK", ec) || fs::is_directory(e.path() / "cpk", ec) ||
                       fs::is_directory(e.path() / "sound", ec) || fs::is_directory(e.path() / "movie", ec) ||
                       fs::is_directory(e.path() / "field", ec) || fs::is_directory(e.path() / "app_config", ec)) {
                found.push_back(e.path());
            }
        }
    }

    std::sort(found.begin(), found.end());
    found.erase(std::unique(found.begin(), found.end()), found.end());
    g_mod_roots = std::move(found);
    for (auto& r : g_mod_roots) log("fs: mod active: %s", r.string().c_str());

    // Crowd removal option (NX_NO_CROWD=1): stub RESRCCROWDUNIT.BIN and activate no-crowd assets
    if (const char* e = std::getenv("NX_NO_CROWD")) {
        if (e[0] == '1' || std::strcmp(e, "true") == 0) {
            log("fs: crowd removal active (NX_NO_CROWD=1): activating no-crowd assets");
            std::string crowd_data;
            // Check if _NoCrowdsAndroid mod folder exists on disk
            fs::path nc_dir = root / "_NoCrowdsAndroid";
            if (!fs::is_directory(nc_dir, ec)) nc_dir = root / "NoCrowdsAndroid";
            if (fs::is_directory(nc_dir, ec)) {
                fs::path nc_romfs = nc_dir / "romfs";
                if (fs::is_directory(nc_romfs, ec)) {
                    g_mod_roots.push_back(nc_romfs);
                    log("fs: crowd removal: mounted %s", nc_romfs.string().c_str());
                } else {
                    g_mod_roots.push_back(nc_dir);
                    log("fs: crowd removal: mounted %s", nc_dir.string().c_str());
                }
                // Try reading the mod's patched RESRCCROWDUNIT.BIN
                fs::path bin = find_case_insensitive(nc_romfs, "CPK/PATCH1/BASE/RESOURCE/RESRCCROWDUNIT.BIN");
                if (bin.empty()) bin = find_case_insensitive(nc_dir, "CPK/PATCH1/BASE/RESOURCE/RESRCCROWDUNIT.BIN");
                if (!bin.empty() && fs::is_regular_file(bin, ec)) {
                    if (FILE* f = plat::fopen_utf8(utf8(bin), "rb")) {
                        char buf[4096];
                        size_t n;
                        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) crowd_data.append(buf, n);
                        std::fclose(f);
                        log("fs: crowd removal: loaded %zu bytes from %s", crowd_data.size(), bin.string().c_str());
                    }
                }
            }
            if (crowd_data.empty()) {
                // Minimal valid RESRCCROWDUNIT.BIN header (magic 0x00290514, count 1000, 0 active entries)
                crowd_data.assign("\x14\x05\x29\x00\x00\x00\x03\xe8\x00\x00\x00\x00\x00\x00\x00\x00", 16);
            }
            g_virtual[virtual_key(fs::u8path("resource/resrccrowdunit.bin"))] = crowd_data;
            g_virtual[virtual_key(fs::u8path("base/resource/resrccrowdunit.bin"))] = crowd_data;
            g_virtual[virtual_key(fs::u8path("cpk/patch1/base/resource/resrccrowdunit.bin"))] = crowd_data;
            g_virtual[virtual_key(fs::u8path("patch1/base/resource/resrccrowdunit.bin"))] = crowd_data;
            g_virtual[virtual_key(fs::u8path("resrccrowdunit.bin"))] = crowd_data;
        }
    }
}

bool safe_rel(const std::string& rel) {  // no ".." part: a mod path never leaves its folder
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        if (rel.compare(i, j - i, "..") == 0) return false;
        i = j + 1;
    }
    return true;
}

// The host file of the highest priority mod that has `rel`, or empty.
fs::path mod_file(const std::string& rel) {
    if (g_mod_roots.empty() || rel.empty() || !safe_rel(rel)) return {};
    std::error_code ec;
    for (auto it = g_mod_roots.rbegin(); it != g_mod_roots.rend(); ++it) {
        fs::path p = *it / fs::u8path(rel);
        if (fs::is_regular_file(p, ec)) return p;
        fs::path ci = find_case_insensitive(*it, rel);
        if (!ci.empty() && fs::is_regular_file(ci, ec)) return ci;
    }
    return {};
}

bool mod_has_dir(const std::string& rel) {
    if (g_mod_roots.empty() || !safe_rel(rel)) return false;
    std::error_code ec;
    for (auto& r : g_mod_roots) {
        if (fs::is_directory(rel.empty() ? r : r / fs::u8path(rel), ec)) return true;
        if (!rel.empty()) {
            fs::path ci = find_case_insensitive(r, rel);
            if (!ci.empty() && fs::is_directory(ci, ec)) return true;
        }
    }
    return false;
}

// ---- mounts ---------------------------------------------------------------------------------------------------

void QueryMountRomCacheSize(CPU& c) {
    st<uint64_t>(c.x[0], 0x1000);
    c.x[0] = kOk;
}

void MountRom(CPU& c) {
    std::lock_guard lk(g_fs);
    std::string name = cstr(c.x[0]);
    scan_mods();
    if (game_image()) {
        g_mounts[name] = data_root() / "extract" / "romfs";
        g_image_mounts[name] = true;
        log("fs: mounted %s: -> the game file's RomFS", name.c_str());
    } else {
        mount(name, data_root() / "extract" / "romfs");
    }
    c.x[0] = kOk;
}

// The save folder of the account::Uid at a guest address: user/save for the first user, user/save_<uid> for the others.
fs::path save_dir_of(uint64_t uid_addr) {
    uint64_t lo = ld<uint64_t>(uid_addr), hi = ld<uint64_t>(uid_addr + 8);
    user_opened(lo, hi);
    return data_root() / "user" / user_save_dir(lo, hi);
}

void EnsureSaveData(CPU& c) {
    std::error_code ec;
    fs::path p = save_dir_of(c.x[0]);
    fs::create_directories(p, ec);
    log("fs: EnsureSaveData -> %s", p.string().c_str());
    c.x[0] = kOk;
}

void MountSaveData(CPU& c) {
    std::lock_guard lk(g_fs);
    std::string name = cstr(c.x[0]);
    mount(name, save_dir_of(c.x[1]));
    c.x[0] = kOk;
}

void Unmount(CPU& c) {
    std::lock_guard lk(g_fs);
    g_mounts.erase(cstr(c.x[0]));
    g_image_mounts.erase(cstr(c.x[0]));
    c.x[0] = kOk;
}

void Commit(CPU& c) { c.x[0] = kOk; }
void EnableGlobalFileDataCache(CPU& c) { c.x[0] = kOk; }
void DisableGlobalFileDataCache(CPU& c) { c.x[0] = kOk; }

// ---- files ----------------------------------------------------------------------------------------------------

void CreateFile(CPU& c) {
    std::lock_guard lk(g_fs);
    fs::path p = resolve(cstr(c.x[0]));
    int64_t size = int64_t(c.x[1]);
    if (p.empty() || !fs::exists(p.parent_path())) {
        c.x[0] = kPathNotFound;
        return;
    }
    if (fs::exists(p)) {
        c.x[0] = kPathAlreadyExists;
        return;
    }
    FILE* f = plat::fopen_utf8(utf8(p), "wb");
    if (f) {
        if (size > 0) {
            plat::fseek64(f, size - 1, SEEK_SET);
            fputc(0, f);
        }
        fclose(f);
    }
    c.x[0] = f ? kOk : kPathNotFound;
}

void DeleteFile(CPU& c) {
    std::lock_guard lk(g_fs);
    fs::path p = resolve(cstr(c.x[0]));
    std::error_code ec;
    c.x[0] = !p.empty() && fs::remove(p, ec) ? kOk : kPathNotFound;
}

void CreateDirectory(CPU& c) {
    std::lock_guard lk(g_fs);
    fs::path p = resolve(cstr(c.x[0]));
    if (p.empty()) {
        c.x[0] = kPathNotFound;
        return;
    }
    if (fs::exists(p)) {
        c.x[0] = kPathAlreadyExists;
        return;
    }
    std::error_code ec;
    c.x[0] = fs::create_directory(p, ec) ? kOk : kPathNotFound;
}

void GetEntryType(CPU& c) {  // (DirectoryEntryType* out, path)
    std::lock_guard lk(g_fs);
    std::string guest = cstr(c.x[1]);
    fs::path p = resolve(guest);
    if (find_virtual(p) || find_virtual_str(guest)) {
        st<uint32_t>(c.x[0], 1);
        c.x[0] = kOk;
        return;
    }
    if (std::string rel; image_rel(guest, rel)) {
        if (find_virtual_str(rel) || !mod_file(rel).empty()) {
            st<uint32_t>(c.x[0], 1);
            c.x[0] = kOk;
            return;
        }
        const nxi::GameImage::Entry* e = game_image()->find(rel);
        if (e) st<uint32_t>(c.x[0], e->dir ? 0 : 1);
        else if (mod_has_dir(rel)) st<uint32_t>(c.x[0], 0), e = &kModDir;
        c.x[0] = e ? kOk : kPathNotFound;
        return;
    }
    std::error_code ec;
    if (p.empty() || !fs::exists(p, ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    st<uint32_t>(c.x[0], fs::is_directory(p) ? 0 : 1);
    c.x[0] = kOk;
}


// ---- CPK Patch Overlay + Auto Font Converter (PATCH1.CPK -> ALL_USEU.CPK) ----
constexpr uint64_t kCpkVirtualBase = 0x1000000000ULL;  // 64 GiB offset for PATCH1.CPK
constexpr uint64_t kCpkFontBase    = 0x2000000000ULL;  // 128 GiB offset for FONT0_AR.FNT

inline uint16_t cpk_be16(const uint8_t* p) { return (uint16_t(p[0]) << 8) | p[1]; }
inline uint32_t cpk_be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
inline uint64_t cpk_be64(const uint8_t* p) { return (uint64_t(cpk_be32(p)) << 32) | cpk_be32(p + 4); }
inline uint16_t cpk_le16(const uint8_t* p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
inline uint32_t cpk_le32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint64_t cpk_le64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= uint64_t(p[i]) << (8 * i);
    return v;
}
inline void cpk_put_be32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
inline void cpk_put_be64(uint8_t* p, uint64_t v) {
    cpk_put_be32(p, uint32_t(v >> 32)); cpk_put_be32(p + 4, uint32_t(v));
}
inline void cpk_put_le32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}

bool cpk_xor_utf(std::vector<uint8_t>& d) {
    if (d.size() < 0x20) return false;
    if (std::memcmp(d.data(), "@UTF", 4) == 0) return false;
    uint32_t m = 0x655F;
    for (uint8_t& b : d) { b ^= uint8_t(m); m = (m * 0x4115u) & 0xFFFFFFFFu; }
    return true;
}

std::string cpk_lower(std::string s) {
    for (char& c : s) {
        if (c == '\\') c = '/';
        else c = char(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool cpk_is_safe_text(const std::string& k) {
    auto ends_with = [&](const char* suf) {
        size_t n = std::strlen(suf);
        return k.size() >= n && k.compare(k.size() - n, n, suf) == 0;
    };
    return ends_with(".bmd") || ends_with(".bf") || ends_with(".pak") || ends_with(".pac") || ends_with(".msg");
}

bool cpk_is_switch_asset(const std::string& k) {
    if (cpk_is_safe_text(k)) return true;
    auto ends_with = [&](const char* suf) {
        size_t n = std::strlen(suf);
        return k.size() >= n && k.compare(k.size() - n, n, suf) == 0;
    };
    return ends_with(".tbl") || ends_with(".ftd") || ends_with(".dat") || ends_with(".bin") ||
           ends_with(".dds") || ends_with(".fnt") || ends_with(".gmd") || ends_with(".plg") ||
           ends_with(".spd") || ends_with(".usm");
}

std::vector<uint8_t> cpk_crilayla(const std::vector<uint8_t>& src) {
    if (src.size() < 0x10 || std::memcmp(src.data(), "CRILAYLA", 8) != 0) return src;
    uint32_t usize = cpk_le32(src.data() + 8);
    uint32_t hoff = cpk_le32(src.data() + 12);
    if (0x10ULL + hoff + 0x100 > src.size() || usize > 64u * 1024u * 1024u) return {};
    std::vector<uint8_t> out(static_cast<size_t>(usize) + 0x100);
    std::memcpy(out.data(), src.data() + 0x10 + hoff, 0x100);

    int64_t pos = static_cast<int64_t>(src.size()) - 0x100 - 1;
    uint32_t bits = 0;
    int nbits = 0;
    auto get = [&](int n) -> uint32_t {
        uint32_t v = 0;
        while (n > 0) {
            if (nbits == 0) {
                bits = (pos >= 0) ? src[static_cast<size_t>(pos--)] : 0;
                nbits = 8;
            }
            int take = std::min(n, nbits);
            v = (v << take) | ((bits >> (nbits - take)) & ((1u << take) - 1u));
            nbits -= take;
            n -= take;
        }
        return v;
    };

    int64_t w = static_cast<int64_t>(usize) + 0x100 - 1;
    while (w >= 0x100) {
        if (get(1)) {
            int64_t back = static_cast<int64_t>(get(13)) + 3;
            uint32_t length = 3;
            const int lbs[4] = {2, 3, 5, 8};
            bool full = true;
            for (int lb : lbs) {
                uint32_t v = get(lb);
                length += v;
                if (v != ((1u << lb) - 1u)) { full = false; break; }
            }
            if (full) {
                while (true) {
                    uint32_t v = get(8);
                    length += v;
                    if (v != 0xFF) break;
                }
            }
            for (uint32_t k = 0; k < length && w >= 0x100; ++k) {
                out[static_cast<size_t>(w)] = out[static_cast<size_t>(w + back)];
                --w;
            }
        } else {
            out[static_cast<size_t>(w--)] = static_cast<uint8_t>(get(8));
        }
    }
    return out;
}

bool cpk_build_sw_font(const std::vector<uint8_t>& pc_raw, const std::vector<uint8_t>& sw_raw, std::vector<uint8_t>& out_fnt) {
    std::vector<uint8_t> pc = cpk_crilayla(pc_raw);
    std::vector<uint8_t> sw = cpk_crilayla(sw_raw);
    constexpr size_t kBase = 0x6BB0;
    if (pc.size() <= kBase + 0x20 || sw.size() <= kBase + 0x20) return false;

    uint16_t pc_glyphs = cpk_le16(pc.data() + 0x0E);
    uint16_t pc_w = cpk_le16(pc.data() + 0x10);
    uint16_t sw_glyphs = cpk_le16(sw.data() + 0x0E);
    uint16_t sw_w = cpk_le16(sw.data() + 0x10);

    if (pc_w == sw_w && pc.size() <= sw.size()) {
        out_fnt = std::move(pc);
        return true;
    }
    if (pc_glyphs != sw_glyphs || pc_w != 96 || sw_w != 48) return false;

    uint32_t pc_dict_sz = cpk_le32(pc.data() + kBase + 4);
    uint32_t pc_pos_sz  = cpk_le32(pc.data() + kBase + 24);
    size_t pc_dict_off = kBase + 0x20;
    size_t pc_pos_off  = pc_dict_off + pc_dict_sz;
    size_t pc_data_off = pc_pos_off + pc_pos_sz;
    if (pc_data_off >= pc.size()) return false;

    uint16_t pc_total = cpk_le16(pc.data() + pc_dict_off);
    uint16_t pc_root  = cpk_le16(pc.data() + pc_dict_off + 2);
    struct HNode { uint16_t id, l, r; };
    std::vector<HNode> pc_nodes(pc_total);
    for (uint16_t i = 0; i < pc_total; ++i) {
        size_t o = pc_dict_off + 6 + size_t(i) * 6;
        pc_nodes[i] = {cpk_le16(pc.data() + o), cpk_le16(pc.data() + o + 2), cpk_le16(pc.data() + o + 4)};
    }

    uint32_t sw_dict_sz = cpk_le32(sw.data() + kBase + 4);
    uint32_t sw_pos_cnt = cpk_le32(sw.data() + kBase + 20);
    uint32_t sw_pos_sz  = cpk_le32(sw.data() + kBase + 24);
    size_t sw_dict_off = kBase + 0x20;
    if (sw_dict_off + sw_dict_sz >= sw.size()) return false;

    uint16_t sw_total = cpk_le16(sw.data() + sw_dict_off);
    uint16_t sw_root  = cpk_le16(sw.data() + sw_dict_off + 2);
    std::vector<HNode> sw_nodes(sw_total);
    for (uint16_t i = 0; i < sw_total; ++i) {
        size_t o = sw_dict_off + 6 + size_t(i) * 6;
        sw_nodes[i] = {cpk_le16(sw.data() + o), cpk_le16(sw.data() + o + 2), cpk_le16(sw.data() + o + 4)};
    }

    std::vector<std::vector<uint8_t>> sw_codes(256);
    auto walk = [&](auto& self, uint16_t node_1b, std::vector<uint8_t>& path) -> void {
        if (node_1b == 0 || node_1b > sw_total) return;
        const HNode& nd = sw_nodes[node_1b - 1];
        if (nd.l == 0) {
            if (nd.r < 256) sw_codes[nd.r] = path;
            return;
        }
        path.push_back(0); self(self, nd.l, path); path.pop_back();
        path.push_back(1); self(self, nd.r, path); path.pop_back();
    };
    std::vector<uint8_t> tmp_path;
    walk(walk, sw_root + 1, tmp_path);

    std::vector<uint8_t> glyphs48(static_cast<size_t>(pc_glyphs) * 2304);
    std::vector<uint8_t> buf96(9216);
    for (uint16_t g = 0; g < pc_glyphs; ++g) {
        uint32_t bp = cpk_le32(pc.data() + pc_pos_off + size_t(g) * 4);
        for (size_t i = 0; i < 9216; ++i) {
            uint16_t cur = pc_root + 1;
            while (cur >= 1 && cur <= pc_total) {
                const HNode& nd = pc_nodes[cur - 1];
                if (nd.l == 0) { buf96[i] = static_cast<uint8_t>(nd.r); break; }
                size_t bi = pc_data_off + (bp >> 3);
                uint8_t bit = (bi < pc.size()) ? ((pc[bi] >> (bp & 7)) & 1u) : 0;
                ++bp;
                cur = bit ? nd.r : nd.l;
            }
        }
        uint8_t* dst = glyphs48.data() + size_t(g) * 2304;
        for (size_t y = 0; y < 48; ++y) {
            size_t r0 = (y * 2) * 96, r1 = r0 + 96;
            for (size_t x = 0; x < 48; ++x) {
                size_t sx = x * 2;
                dst[y * 48 + x] = static_cast<uint8_t>(
                    (uint32_t(buf96[r0 + sx]) + buf96[r0 + sx + 1] + buf96[r1 + sx] + buf96[r1 + sx + 1]) >> 2);
            }
        }
    }

    auto encode_lut = [&](const uint8_t lut[256], std::vector<uint8_t>& out_bits, std::vector<uint32_t>& pos_entries) {
        out_bits.clear();
        out_bits.reserve(2 * 1024 * 1024);
        pos_entries.assign(sw_pos_cnt, 0);
        uint8_t cur_byte = 0;
        int cur_bit = 0;
        for (uint16_t g = 0; g < pc_glyphs; ++g) {
            pos_entries[g] = static_cast<uint32_t>(out_bits.size() * 8 + cur_bit);
            const uint8_t* gptr = glyphs48.data() + size_t(g) * 2304;
            for (size_t i = 0; i < 2304; ++i) {
                const auto& code = sw_codes[lut[gptr[i]]];
                for (uint8_t bit : code) {
                    if (bit) cur_byte |= static_cast<uint8_t>(1u << cur_bit);
                    if (++cur_bit == 8) {
                        out_bits.push_back(cur_byte);
                        cur_byte = 0;
                        cur_bit = 0;
                    }
                }
            }
        }
        pos_entries[pc_glyphs] = static_cast<uint32_t>(out_bits.size() * 8 + cur_bit);
        if (cur_bit > 0) out_bits.push_back(cur_byte);
    };

    uint8_t lut5[256], lut3[256], lut2[256];
    for (int x = 0; x < 256; ++x) {
        lut5[x] = (x < 32) ? 1 : (x < 96) ? 64 : (x < 160) ? 128 : (x < 216) ? 191 : 255;
        lut3[x] = (x < 48) ? 1 : (x < 180) ? 128 : 255;
        lut2[x] = (x < 96) ? 1 : 255;
    }

    std::vector<uint8_t> out_bits;
    std::vector<uint32_t> pos_entries;
    const uint8_t* luts[3] = {lut5, lut3, lut2};
    for (const uint8_t* lut : luts) {
        encode_lut(lut, out_bits, pos_entries);
        size_t est = kBase + 0x20 + sw_dict_sz + sw_pos_sz + out_bits.size();
        if (est <= sw.size()) break;
    }

    size_t total_sz = kBase + 0x20 + sw_dict_sz + sw_pos_sz + out_bits.size();
    out_fnt.resize(total_sz);
    std::memcpy(out_fnt.data(), sw.data(), kBase);
    for (size_t i = 0x0424; i < 0x0424 + size_t(pc_glyphs) * 2; ++i) {
        int v = (int(pc[i]) + 1) / 2;
        out_fnt[i] = static_cast<uint8_t>(std::min(48, std::max(0, v)));
    }
    uint8_t* sh = out_fnt.data() + kBase;
    cpk_put_le32(sh + 0,  0x20);
    cpk_put_le32(sh + 4,  sw_dict_sz);
    cpk_put_le32(sh + 8,  static_cast<uint32_t>(out_bits.size()));
    cpk_put_le32(sh + 12, pos_entries[pc_glyphs]);
    cpk_put_le32(sh + 16, 48 * 48);
    cpk_put_le32(sh + 20, sw_pos_cnt);
    cpk_put_le32(sh + 24, sw_pos_sz);
    cpk_put_le32(sh + 28, uint32_t(pc_glyphs) * 48u * 48u);

    std::memcpy(out_fnt.data() + kBase + 0x20, sw.data() + sw_dict_off, sw_dict_sz);
    size_t out_pos_off = kBase + 0x20 + sw_dict_sz;
    for (uint32_t i = 0; i < sw_pos_cnt; ++i) {
        cpk_put_le32(out_fnt.data() + out_pos_off + size_t(i) * 4, pos_entries[i]);
    }
    std::memcpy(out_fnt.data() + out_pos_off + sw_pos_sz, out_bits.data(), out_bits.size());

    uint32_t sw_delta = static_cast<uint32_t>(sw.size()) - cpk_le32(sw.data() + 4);
    cpk_put_le32(out_fnt.data() + 4, (total_sz > sw_delta) ? static_cast<uint32_t>(total_sz - sw_delta) : 0);
    return true;
}

struct CpkPatchEntry {
    uint64_t disk_offset;
    uint32_t file_size;
    uint32_t extract_size;
};

struct CpkOverlay {
    bool initialized = false;
    bool active = false;
    FILE* patch_fp = nullptr;
    uint64_t patch_file_size = 0;
    FILE* font_fp = nullptr;
    uint64_t font_file_size = 0;
    uint64_t toc_utf_off = 0;
    std::vector<uint8_t> patched_toc;
};
CpkOverlay g_cpk_overlay;

template <typename ReadFn>
bool cpk_read_header_info(ReadFn&& rd, uint64_t& toc_off, uint64_t& toc_size, uint64_t& content_off) {
    uint8_t h[16];
    if (rd(0, h, 16) != 16 || std::memcmp(h, "CPK ", 4) != 0) return false;
    uint64_t utf_sz = cpk_le64(h + 8);
    if (utf_sz < 0x20 || utf_sz > 4 * 1024 * 1024) return false;
    std::vector<uint8_t> d(static_cast<size_t>(utf_sz));
    if (rd(16, d.data(), utf_sz) != utf_sz) return false;
    cpk_xor_utf(d);
    if (std::memcmp(d.data(), "@UTF", 4) != 0) return false;

    const uint8_t* p = d.data();
    uint32_t rows_off = 8 + cpk_be16(p + 10);
    uint32_t strings_off = 8 + cpk_be32(p + 12);
    uint16_t ncols = cpk_be16(p + 24);
    uint16_t row_len = cpk_be16(p + 26);
    uint32_t nrows = cpk_be32(p + 28);
    if (nrows == 0 || rows_off + row_len > d.size()) return false;

    auto cstr = [&](uint32_t o) -> std::string {
        size_t pos = strings_off + o;
        if (pos >= d.size()) return {};
        size_t n = 0;
        while (pos + n < d.size() && p[pos + n] != 0) ++n;
        return std::string(reinterpret_cast<const char*>(p + pos), n);
    };
    auto val_sz = [](uint8_t t) -> uint32_t {
        switch (t) {
            case 0: case 1: return 1;
            case 2: case 3: return 2;
            case 4: case 5: case 8: case 10: return 4;
            case 6: case 7: case 9: case 11: return 8;
            default: return 0;
        }
    };
    auto read_u64 = [&](uint8_t t, size_t off) -> uint64_t {
        if (t == 6 || t == 7) return cpk_be64(p + off);
        if (t == 4 || t == 5) return cpk_be32(p + off);
        if (t == 2 || t == 3) return cpk_be16(p + off);
        if (t == 0 || t == 1) return p[off];
        return 0;
    };

    toc_off = toc_size = content_off = 0;
    size_t col_pos = 0x20;
    size_t rpos = rows_off;
    for (uint16_t i = 0; i < ncols && col_pos + 5 <= d.size(); ++i) {
        uint8_t flags = p[col_pos];
        uint32_t nameo = cpk_be32(p + col_pos + 1);
        col_pos += 5;
        uint8_t st = flags & 0xF0, t = flags & 0x0F;
        uint32_t sz = val_sz(t);
        if (sz == 0) return false;
        std::string name = cstr(nameo);
        uint64_t v = 0;
        if (st == 0x30) { v = read_u64(t, col_pos); col_pos += sz; }
        else if (st == 0x50) { v = read_u64(t, rpos); rpos += sz; }
        if (name == "TocOffset") toc_off = v;
        else if (name == "TocSize") toc_size = v;
        else if (name == "ContentOffset") content_off = v;
    }
    return toc_off != 0 && toc_size >= 0x20;
}

template <typename ReadFn, typename FontCb>
bool cpk_parse_toc_and_patch(ReadFn&& rd, uint64_t toc_off, uint64_t toc_size,
                             std::vector<uint8_t>& out_toc, bool& was_masked,
                             std::unordered_map<std::string, CpkPatchEntry>* out_map,
                             uint64_t base_for_map,
                             const std::unordered_map<std::string, CpkPatchEntry>* patch_map,
                             uint64_t all_base, size_t& patched_count,
                             uint64_t& font_sz, FontCb&& ensure_font_cb,
                             bool is_switch_patch = false) {
    uint8_t h[16];
    if (rd(toc_off, h, 16) != 16 || std::memcmp(h, "TOC ", 4) != 0) return false;
    uint64_t utf_sz = cpk_le64(h + 8);
    if (utf_sz < 0x20 || utf_sz > 64 * 1024 * 1024) return false;
    out_toc.resize(static_cast<size_t>(utf_sz));
    if (rd(toc_off + 16, out_toc.data(), utf_sz) != utf_sz) return false;

    was_masked = cpk_xor_utf(out_toc);
    if (std::memcmp(out_toc.data(), "@UTF", 4) != 0) return false;

    uint8_t* p = out_toc.data();
    uint32_t rows_off = 8 + cpk_be16(p + 10);
    uint32_t strings_off = 8 + cpk_be32(p + 12);
    uint16_t ncols = cpk_be16(p + 24);
    uint16_t row_len = cpk_be16(p + 26);
    uint32_t nrows = cpk_be32(p + 28);
    if (rows_off + uint64_t(nrows) * row_len > out_toc.size()) return false;

    auto cstr = [&](uint32_t o) -> std::string {
        size_t pos = strings_off + o;
        if (pos >= out_toc.size()) return {};
        size_t n = 0;
        while (pos + n < out_toc.size() && p[pos + n] != 0) ++n;
        return std::string(reinterpret_cast<const char*>(p + pos), n);
    };
    auto val_sz = [](uint8_t t) -> uint32_t {
        switch (t) {
            case 0: case 1: return 1;
            case 2: case 3: return 2;
            case 4: case 5: case 8: case 10: return 4;
            case 6: case 7: case 9: case 11: return 8;
            default: return 0;
        }
    };

    struct ColInfo { std::string name; uint8_t st, t; uint32_t rel_off; std::string const_str; };
    std::vector<ColInfo> cols;
    size_t col_pos = 0x20;
    uint32_t row_off = 0;
    for (uint16_t i = 0; i < ncols && col_pos + 5 <= out_toc.size(); ++i) {
        uint8_t flags = p[col_pos];
        uint32_t nameo = cpk_be32(p + col_pos + 1);
        col_pos += 5;
        uint8_t st = flags & 0xF0, t = flags & 0x0F;
        uint32_t sz = val_sz(t);
        if (sz == 0) return false;
        ColInfo ci{cstr(nameo), st, t, row_off, ""};
        if (st == 0x30) {
            if (t == 0xA) ci.const_str = cstr(cpk_be32(p + col_pos));
            col_pos += sz;
        } else if (st == 0x50) {
            row_off += sz;
        }
        cols.push_back(std::move(ci));
    }

    int c_dir = -1, c_file = -1, c_fs = -1, c_es = -1, c_fo = -1;
    for (int i = 0; i < int(cols.size()); ++i) {
        if (cols[i].name == "DirName") c_dir = i;
        else if (cols[i].name == "FileName") c_file = i;
        else if (cols[i].name == "FileSize") c_fs = i;
        else if (cols[i].name == "ExtractSize") c_es = i;
        else if (cols[i].name == "FileOffset") c_fo = i;
    }
    if (c_file < 0 || c_fs < 0 || c_es < 0 || c_fo < 0) return false;

    for (uint32_t r = 0; r < nrows; ++r) {
        uint8_t* rp = p + rows_off + size_t(r) * row_len;
        auto get_str = [&](int idx) -> std::string {
            if (idx < 0) return {};
            if (cols[idx].st == 0x30) return cols[idx].const_str;
            if (cols[idx].st == 0x50 && cols[idx].t == 0xA) return cstr(cpk_be32(rp + cols[idx].rel_off));
            return {};
        };
        std::string dir = cpk_lower(get_str(c_dir));
        std::string fn = cpk_lower(get_str(c_file));
        std::string key = dir.empty() ? fn : (dir + "/" + fn);

        if (out_map) {
            if (key.rfind("en/", 0) == 0) key = key.substr(3);
            else if (key.rfind("patch1/", 0) == 0) key = key.substr(7);
            if (!cpk_is_switch_asset(key)) continue;
            uint32_t fs_v = (cols[c_fs].st == 0x50) ? cpk_be32(rp + cols[c_fs].rel_off) : 0;
            uint32_t es_v = (cols[c_es].st == 0x50) ? cpk_be32(rp + cols[c_es].rel_off) : fs_v;
            uint64_t fo_v = 0;
            if (cols[c_fo].st == 0x50) {
                fo_v = (cols[c_fo].t == 6 || cols[c_fo].t == 7) ? cpk_be64(rp + cols[c_fo].rel_off) : cpk_be32(rp + cols[c_fo].rel_off);
            }
            (*out_map)[key] = CpkPatchEntry{base_for_map + fo_v, fs_v, es_v};
        } else if (patch_map) {
            if (key == "en/font/font0.fnt" &&
                cols[c_fs].st == 0x50 && cols[c_es].st == 0x50 && cols[c_fo].st == 0x50) {
                if (font_sz == 0) {
                    uint32_t orig_fs = cpk_be32(rp + cols[c_fs].rel_off);
                    uint64_t orig_fo = (cols[c_fo].t == 6 || cols[c_fo].t == 7) ? cpk_be64(rp + cols[c_fo].rel_off) : cpk_be32(rp + cols[c_fo].rel_off);
                    font_sz = ensure_font_cb(all_base + orig_fo, orig_fs);
                }
                if (font_sz > 0) {
                    uint64_t new_rel = kCpkFontBase - all_base;
                    cpk_put_be32(rp + cols[c_fs].rel_off, static_cast<uint32_t>(font_sz));
                    cpk_put_be32(rp + cols[c_es].rel_off, static_cast<uint32_t>(font_sz));
                    if (cols[c_fo].t == 6 || cols[c_fo].t == 7) cpk_put_be64(rp + cols[c_fo].rel_off, new_rel);
                    patched_count++;
                    continue;
                }
            }
            if (!(is_switch_patch ? cpk_is_switch_asset(key) : cpk_is_safe_text(key))) continue;
            auto it = patch_map->find(key);
            if (it == patch_map->end() && key.rfind("en/", 0) == 0) {
                it = patch_map->find(key.substr(3));
            }
            if (it != patch_map->end() && cols[c_fs].st == 0x50 && cols[c_es].st == 0x50 && cols[c_fo].st == 0x50) {
                uint64_t new_rel = (kCpkVirtualBase + it->second.disk_offset) - all_base;
                cpk_put_be32(rp + cols[c_fs].rel_off, it->second.file_size);
                cpk_put_be32(rp + cols[c_es].rel_off, it->second.extract_size);
                if (cols[c_fo].t == 6 || cols[c_fo].t == 7) cpk_put_be64(rp + cols[c_fo].rel_off, new_rel);
                patched_count++;
            }
        }
    }
    return true;
}

void init_cpk_overlay(const nxi::GameImage::Entry* all_entry) {
    if (g_cpk_overlay.initialized) return;
    g_cpk_overlay.initialized = true;
    fs::path patch_path = mod_file("cpk/patch1.cpk");
    if (patch_path.empty()) return;
    FILE* pf = plat::fopen_utf8(utf8(patch_path), "rb");
    if (!pf) return;

    plat::fseek64(pf, 0, SEEK_END);
    uint64_t pf_size = uint64_t(plat::ftell64(pf));

    FILE* ff = nullptr;
    uint64_t ff_size = 0;
    if (fs::path fp = mod_file("font0_ar.fnt"); !fp.empty()) {
        ff = plat::fopen_utf8(utf8(fp), "rb");
        if (ff) {
            plat::fseek64(ff, 0, SEEK_END);
            ff_size = uint64_t(plat::ftell64(ff));
        }
    }

    auto rd_patch = [&](uint64_t off, void* dst, uint64_t sz) -> uint64_t {
        return plat::read_at(pf, int64_t(off), dst, sz);
    };
    auto rd_all = [&](uint64_t off, void* dst, uint64_t sz) -> uint64_t {
        return game_image()->read(*all_entry, off, dst, sz);
    };

    uint64_t p_toc_off = 0, p_toc_sz = 0, p_cont_off = 0;
    uint64_t a_toc_off = 0, a_toc_sz = 0, a_cont_off = 0;
    if (!cpk_read_header_info(rd_patch, p_toc_off, p_toc_sz, p_cont_off) ||
        !cpk_read_header_info(rd_all, a_toc_off, a_toc_sz, a_cont_off)) {
        std::fclose(pf);
        if (ff) std::fclose(ff);
        return;
    }

    uint64_t p_base = (p_cont_off && p_cont_off < p_toc_off) ? p_cont_off : p_toc_off;
    uint64_t a_base = (a_cont_off && a_cont_off < a_toc_off) ? a_cont_off : a_toc_off;

    std::vector<uint8_t> tmp_toc;
    bool dummy_mask = false;
    size_t dummy_cnt = 0;
    uint64_t dummy_fsz = 0;
    auto noop_cb = [](uint64_t, uint32_t) -> uint64_t { return 0; };
    std::unordered_map<std::string, CpkPatchEntry> patch_map;
    if (!cpk_parse_toc_and_patch(rd_patch, p_toc_off, p_toc_sz, tmp_toc, dummy_mask, &patch_map, p_base, nullptr, 0, dummy_cnt, dummy_fsz, noop_cb)) {
        std::fclose(pf);
        if (ff) std::fclose(ff);
        return;
    }

    bool is_switch_patch = false;
    if (auto it = patch_map.find("font/font0.fnt"); it != patch_map.end() && it->second.file_size > 0 && it->second.file_size <= 16u * 1024u * 1024u) {
        std::vector<uint8_t> raw(static_cast<size_t>(it->second.file_size));
        if (rd_patch(it->second.disk_offset, raw.data(), it->second.file_size) == it->second.file_size) {
            std::vector<uint8_t> fnt = cpk_crilayla(raw);
            if (fnt.size() >= 0x12 && cpk_le16(fnt.data() + 0x10) <= 48) {
                is_switch_patch = true;
            }
        }
    }
    if (is_switch_patch && ff) {
        std::fclose(ff);
        ff = nullptr;
        ff_size = 0;
    }

    auto ensure_font = [&](uint64_t sw_off, uint32_t sw_sz) -> uint64_t {
        if (is_switch_patch) return 0;
        auto it = patch_map.find("font/font0.fnt");
        if (it == patch_map.end() || sw_sz == 0 || sw_sz > 16u * 1024u * 1024u) return 0;
        std::vector<uint8_t> sw_raw(static_cast<size_t>(sw_sz));
        std::vector<uint8_t> pc_raw(static_cast<size_t>(it->second.file_size));
        if (rd_all(sw_off, sw_raw.data(), sw_sz) != sw_sz) return 0;
        if (rd_patch(it->second.disk_offset, pc_raw.data(), it->second.file_size) != it->second.file_size) return 0;
        std::vector<uint8_t> out_fnt;
        if (!cpk_build_sw_font(pc_raw, sw_raw, out_fnt)) return 0;
        fs::path out_path = patch_path.parent_path().parent_path() / "FONT0_AR.FNT";
        if (FILE* wf = plat::fopen_utf8(utf8(out_path), "wb")) {
            std::fwrite(out_fnt.data(), 1, out_fnt.size(), wf);
            std::fclose(wf);
            ff = plat::fopen_utf8(utf8(out_path), "rb");
            if (ff) {
                log("fs: auto-converted FONT0_AR.FNT (%zu bytes)", out_fnt.size());
                return out_fnt.size();
            }
        }
        return 0;
    };

    bool all_masked = false;
    size_t patched_cnt = 0;
    if (!cpk_parse_toc_and_patch(rd_all, a_toc_off, a_toc_sz, g_cpk_overlay.patched_toc, all_masked, nullptr, 0, &patch_map, a_base, patched_cnt, ff_size, ensure_font, is_switch_patch) ||
        patched_cnt == 0) {
        g_cpk_overlay.patched_toc.clear();
        std::fclose(pf);
        if (ff) std::fclose(ff);
        return;
    }

    if (all_masked) {
        uint32_t m = 0x655F;
        for (uint8_t& b : g_cpk_overlay.patched_toc) { b ^= uint8_t(m); m = (m * 0x4115u) & 0xFFFFFFFFu; }
    }

    g_cpk_overlay.patch_fp = pf;
    g_cpk_overlay.patch_file_size = pf_size;
    g_cpk_overlay.font_fp = ff;
    g_cpk_overlay.font_file_size = ff_size;
    g_cpk_overlay.toc_utf_off = a_toc_off + 16;
    g_cpk_overlay.active = true;
    log("fs: CPK overlay active: patched %zu / %zu files (font_ar=%llu)",
        patched_cnt, patch_map.size(), (unsigned long long)ff_size);
}

void OpenFile(CPU& c) {  // (FileHandle* out, path, int mode: 1 read, 2 write, 4 append)
    std::lock_guard lk(g_fs);
    std::string guest = cstr(c.x[1]);
    fs::path p = resolve(guest);
    int mode = int(c.x[2]);
    const std::string* v = find_virtual(p);
    if (!v) v = find_virtual_str(guest);
    if (!v) {
        if (std::string rel; image_rel(guest, rel)) {
            v = find_virtual_str(rel);
        }
    }
    if (v) {  // served directly from memory (no std::tmpfile on Android)
        uint64_t h = g_next++;
        g_files[h] = std::make_shared<File>(v, guest);
        st<uint64_t>(c.x[0], h);
        note_open("OpenFile", guest, "virtual");
        if (trace_fs()) log("fs: OpenFile(%s) -> virtual, %zu bytes", guest.c_str(), v->size());
        c.x[0] = kOk;
        return;
    }
    if (std::string rel; image_rel(guest, rel)) {  // the game image's RomFS: read only
        if (fs::path mp = mod_file(rel); !mp.empty()) {  // a mod's file replaces (or adds to) the game's
            if (FILE* f = plat::fopen_utf8(utf8(mp), "rb")) {
                uint64_t h = g_next++;
                g_files[h] = std::make_shared<File>(f, guest);
                st<uint64_t>(c.x[0], h);
                note_open("OpenFile", guest, "ok (mod)");
                log("fs: mod file %s", rel.c_str());
                c.x[0] = kOk;
                return;
            }
        }
        const nxi::GameImage::Entry* e = game_image()->find(rel);
        if (!e || e->dir) {
            note_open("OpenFile", guest, "not in the game file");
            if (trace_fs()) log("fs: OpenFile(%s) not found in the game file", guest.c_str());
            c.x[0] = kPathNotFound;
            return;
        }
        uint64_t h = g_next++;
        auto fobj = std::make_shared<File>(e, guest);
        if (cpk_lower(rel) == "cpk/all_useu.cpk") {
            init_cpk_overlay(e);
            if (g_cpk_overlay.active) fobj->is_all_useu = true;
        }
        g_files[h] = std::move(fobj);
        st<uint64_t>(c.x[0], h);
        note_open("OpenFile", guest, "ok (game file)");
        if (trace_fs()) log("fs: OpenFile(%s, %d) -> %llu (game file)", guest.c_str(), mode, (unsigned long long)h);
        c.x[0] = kOk;
        return;
    }
    std::error_code ec;
    if (p.empty() || !fs::is_regular_file(p, ec)) {
        note_open("OpenFile", guest, p.empty() ? "unknown mount" : "not found");
        if (trace_fs()) log("fs: OpenFile(%s) not found", guest.c_str());
        c.x[0] = kPathNotFound;
        return;
    }
    FILE* f = plat::fopen_utf8(utf8(p), (mode & 2) ? "r+b" : "rb");
    if (!f) {
        note_open("OpenFile", guest, "the host could not open it");
        if (trace_fs()) log("fs: OpenFile(%s) failed to open on the host (errno %d)", guest.c_str(), errno);
        c.x[0] = kPathNotFound;
        return;
    }
    uint64_t h = g_next++;
    g_files[h] = std::make_shared<File>(f, guest);
    st<uint64_t>(c.x[0], h);
    note_open("OpenFile", guest, "ok");
    if (trace_fs()) log("fs: OpenFile(%s, %d) -> %llu", guest.c_str(), mode, (unsigned long long)h);
    c.x[0] = kOk;
}

std::shared_ptr<File> open_file(uint64_t h) {
    std::lock_guard lk(g_fs);
    auto it = g_files.find(h);
    return it == g_files.end() ? nullptr : it->second;
}

void CloseFile(CPU& c) {
    std::lock_guard lk(g_fs);
    g_files.erase(c.x[0]);
}

void GetFileSize(CPU& c) {  // (s64* out, FileHandle)
    auto file = open_file(c.x[1]);
    if (!file) {
        c.x[0] = kTargetNotFound;
        return;
    }
    if (file->virt) {
        st<int64_t>(c.x[0], int64_t(file->virt->size()));
        c.x[0] = kOk;
        return;
    }
    if (file->entry) {
        uint64_t sz = file->entry->size;
        if (file->is_all_useu && g_cpk_overlay.active) {
            sz = std::max<uint64_t>(sz, kCpkFontBase + g_cpk_overlay.font_file_size + 0x100000ULL);
        }
        st<int64_t>(c.x[0], int64_t(sz));
        c.x[0] = kOk;
        return;
    }
    std::lock_guard lk(g_fs);  // the FILE position is shared with writers
    FILE* f = file->f;
    int64_t cur = plat::ftell64(f);
    plat::fseek64(f, 0, SEEK_END);
    st<int64_t>(c.x[0], plat::ftell64(f));
    if (g_trace) log("fs: size %s = %lld", file->path.c_str(), (long long)ld<int64_t>(c.x[0]));
    plat::fseek64(f, cur, SEEK_SET);
    c.x[0] = kOk;
}

uint64_t read_at(const File& file, int64_t off, uint64_t buf, uint64_t size) {
    if (file.virt) {
        if (off < 0 || uint64_t(off) >= file.virt->size()) return 0;
        uint64_t avail = file.virt->size() - uint64_t(off);
        uint64_t n = std::min(size, avail);
        if (n) std::memcpy(reinterpret_cast<void*>(buf), file.virt->data() + off, size_t(n));
        return n;
    }
    uint64_t t0 = plat::monotonic_ns();
    if (file.is_all_useu && g_cpk_overlay.active && off >= 0) {
        uint64_t uoff = uint64_t(off);
        if (uoff >= kCpkFontBase && g_cpk_overlay.font_fp) {
            return plat::read_at(g_cpk_overlay.font_fp, int64_t(uoff - kCpkFontBase), reinterpret_cast<void*>(buf), size);
        }
        if (uoff >= kCpkVirtualBase) {
            return plat::read_at(g_cpk_overlay.patch_fp, int64_t(uoff - kCpkVirtualBase), reinterpret_cast<void*>(buf), size);
        }
        uint64_t n = game_image()->read(*file.entry, uoff, reinterpret_cast<void*>(buf), size);
        uint64_t t_beg = g_cpk_overlay.toc_utf_off;
        uint64_t t_end = t_beg + g_cpk_overlay.patched_toc.size();
        if (uoff < t_end && uoff + n > t_beg) {
            uint64_t ov_beg = std::max<uint64_t>(uoff, t_beg);
            uint64_t ov_end = std::min<uint64_t>(uoff + n, t_end);
            std::memcpy(reinterpret_cast<uint8_t*>(buf) + (ov_beg - uoff),
                        g_cpk_overlay.patched_toc.data() + (ov_beg - t_beg),
                        size_t(ov_end - ov_beg));
        }
        return n;
    }
    uint64_t n = file.entry ? game_image()->read(*file.entry, uint64_t(off), reinterpret_cast<void*>(buf), size)
                            : plat::read_at(file.f, off, reinterpret_cast<void*>(buf), size);
    uint64_t ms = (plat::monotonic_ns() - t0) / 1'000'000;
    if (g_trace) log("fs: read %s at %lld size %llu -> %llu", file.path.c_str(), (long long)off, (unsigned long long)size,
                     (unsigned long long)n);
    if (trace_fs() && file.path.find(".bwav") != std::string::npos) {  // streamed audio: is it being consumed?
        static std::mutex m;
        static std::map<std::string, uint64_t> reads;
        std::lock_guard lk(m);
        uint64_t k = ++reads[file.path];
        if (k <= 3 || k % 50 == 0) log("fs: stream read #%llu %s at %lld", (unsigned long long)k, file.path.c_str(), (long long)off);
    }
    if (ms >= 30)
        log("fs: slow read %s: %llu bytes at %lld took %llu ms", file.path.c_str(), (unsigned long long)size,
            (long long)off, (unsigned long long)ms);
    return n;
}

void ReadFileOut(CPU& c) {  // (size_t* out, FileHandle, s64 off, void* buf, size_t size)
    auto file = open_file(c.x[1]);
    if (!file) {
        c.x[0] = kTargetNotFound;
        return;
    }
    st<uint64_t>(c.x[0], read_at(*file, int64_t(c.x[2]), c.x[3], c.x[4]));
    c.x[0] = kOk;
}

void ReadFile(CPU& c) {  // (FileHandle, s64 off, void* buf, size_t size)
    auto file = open_file(c.x[0]);
    if (!file) {
        c.x[0] = kTargetNotFound;
        return;
    }
    read_at(*file, int64_t(c.x[1]), c.x[2], c.x[3]);
    c.x[0] = kOk;
}

void WriteFile(CPU& c) {  // (FileHandle, s64 off, const void* buf, size_t size, const WriteOption&)
    auto file = open_file(c.x[0]);
    if (!file || !file->f) {  // the game image is read only
        c.x[0] = kTargetNotFound;
        return;
    }
    std::lock_guard lk(g_fs);
    plat::fseek64(file->f, int64_t(c.x[1]), SEEK_SET);
    fwrite(reinterpret_cast<const void*>(c.x[2]), 1, c.x[3], file->f);
    fflush(file->f);  // positional reads bypass the FILE buffer (saves only: rare and small)
    c.x[0] = kOk;
}

void FlushFile(CPU& c) {
    if (auto file = open_file(c.x[0]); file && file->f) {
        std::lock_guard lk(g_fs);
        fflush(file->f);
    }
    c.x[0] = kOk;
}

// ---- directories ----------------------------------------------------------------------------------------------

void OpenDirectory(CPU& c) {  // (DirectoryHandle* out, path, int mode: 1 dirs, 2 files)
    std::lock_guard lk(g_fs);
    fs::path p = resolve(cstr(c.x[1]));
    int mode = int(c.x[2]);
    if (std::string rel; image_rel(cstr(c.x[1]), rel)) {
        const nxi::GameImage::Entry* e = game_image()->find(rel);
        bool in_game = e && e->dir, in_mod = mod_has_dir(rel);
        note_open("OpenDirectory", cstr(c.x[1]), in_game || in_mod ? "ok (game file)" : "not in the game file");
        if (!in_game && !in_mod) {
            c.x[0] = kPathNotFound;
            return;
        }
        Dir d;
        d.from_image = true;
        // The game's folder merged with the same folder of each mod (a mod's file wins; new names are added).
        std::vector<std::pair<std::string, nxi::GameImage::Entry>> all;
        std::unordered_map<std::string, size_t> at;
        if (in_game) all = game_image()->list(rel);
        for (size_t i = 0; i < all.size(); i++) at[all[i].first] = i;
        std::error_code ec;
        for (auto& root : g_mod_roots) {
            fs::path dir = rel.empty() ? root : root / fs::u8path(rel);
            if (!safe_rel(rel) || !fs::is_directory(dir, ec)) continue;
            for (auto& me : fs::directory_iterator(dir, ec)) {
                auto u8 = me.path().filename().u8string();
                std::string name(u8.begin(), u8.end());
                nxi::GameImage::Entry en;
                en.dir = me.is_directory(ec);
                en.size = en.dir ? 0 : uint64_t(me.file_size(ec));
                if (auto f = at.find(name); f != at.end()) {
                    if (!(all[f->second].second.dir && en.dir)) all[f->second].second = en;  // dir + dir: keep
                } else {
                    at[name] = all.size();
                    all.emplace_back(name, en);
                }
            }
        }
        for (auto& kid : all)
            if ((kid.second.dir && (mode & 1)) || (!kid.second.dir && (mode & 2))) d.image.push_back(kid);
        uint64_t h = g_next++;
        g_dirs[h] = std::move(d);
        st<uint64_t>(c.x[0], h);
        c.x[0] = kOk;
        return;
    }
    std::error_code ec;
    bool found = !p.empty() && fs::is_directory(p, ec);
    note_open("OpenDirectory", cstr(c.x[1]), found ? "ok" : "not found");
    if (trace_fs()) log("fs: OpenDirectory(%s, %d)%s", cstr(c.x[1]).c_str(), mode, found ? "" : " not found");
    if (!found) {
        c.x[0] = kPathNotFound;
        return;
    }
    Dir d;
    for (auto& e : fs::directory_iterator(p, ec)) {
        bool dir = e.is_directory();
        if ((dir && (mode & 1)) || (!dir && (mode & 2))) d.entries.push_back(e);
    }
    uint64_t h = g_next++;
    g_dirs[h] = std::move(d);
    st<uint64_t>(c.x[0], h);
    c.x[0] = kOk;
}

void ReadDirectory(CPU& c) {  // (s64* out_count, DirectoryEntry* entries, DirectoryHandle, s64 max)
    std::lock_guard lk(g_fs);
    auto it = g_dirs.find(c.x[2]);
    if (it == g_dirs.end()) {
        c.x[0] = kTargetNotFound;
        return;
    }
    Dir& d = it->second;
    int64_t n = 0, max = int64_t(c.x[3]);
    for (; d.from_image && n < max && d.pos < d.image.size(); n++, d.pos++) {
        const auto& [name, e] = d.image[d.pos];
        uint64_t out = c.x[1] + uint64_t(n) * 0x310;
        std::memset(reinterpret_cast<void*>(out), 0, 0x310);
        std::memcpy(reinterpret_cast<void*>(out), name.c_str(), std::min<size_t>(name.size(), 0x300));
        st<int8_t>(out + 0x304, e.dir ? 0 : 1);
        st<int64_t>(out + 0x308, e.dir ? 0 : int64_t(e.size));
    }
    for (; !d.from_image && n < max && d.pos < d.entries.size(); n++, d.pos++) {
        const auto& e = d.entries[d.pos];
        uint64_t out = c.x[1] + uint64_t(n) * 0x310;
        std::memset(reinterpret_cast<void*>(out), 0, 0x310);
        auto u8 = e.path().filename().u8string();
        std::string name(u8.begin(), u8.end());
        std::memcpy(reinterpret_cast<void*>(out), name.c_str(), std::min<size_t>(name.size(), 0x300));
        bool dir = e.is_directory();
        st<int8_t>(out + 0x304, dir ? 0 : 1);
        st<int64_t>(out + 0x308, dir ? 0 : int64_t(e.file_size()));
    }
    st<int64_t>(c.x[0], n);
    c.x[0] = kOk;
}

void GetDirectoryEntryCount(CPU& c) {  // (s64* out, DirectoryHandle)
    std::lock_guard lk(g_fs);
    auto it = g_dirs.find(c.x[1]);
    st<int64_t>(c.x[0], it == g_dirs.end() ? 0 : int64_t(it->second.count()));
    c.x[0] = kOk;
}

void CloseDirectory(CPU& c) {
    std::lock_guard lk(g_fs);
    g_dirs.erase(c.x[0]);
}

// ---- cache storage --------------------------------------------------------------------------------------------

void OpenCacheStorageList(CPU& c) {
    st<uint64_t>(c.x[0], 1);
    c.x[0] = kOk;
}
void ReadCacheStorageList(CPU& c) {  // (int* out, CacheStorageInfo*, handle, int)
    st<int32_t>(c.x[0], 0);
    c.x[0] = kOk;
}
void CloseCacheStorageList(CPU& c) {}
void CreateCacheStorage(CPU& c) { c.x[0] = kOk; }
void DeleteCacheStorage(CPU& c) { c.x[0] = kOk; }
void MountCacheStorage(CPU& c) {  // (name, int index)
    std::lock_guard lk(g_fs);
    mount(cstr(c.x[0]), data_root() / "user" / ("cache" + std::to_string(int(c.x[1]))));
    c.x[0] = kOk;
}

// ---- SDK 16 additions (Super Mario Bros. Wonder) ---------------------------------------------------------------
// MountRom(name) without a cache buffer, and ReadFile(size_t* out, FileHandle, s64, void*, size_t, const ReadOption&)
// are the older calls with one argument less / more: the same functions serve them.

void IsSaveDataExisting(CPU& c) { c.x[0] = 1; }  // (const account::Uid&) -> bool: EnsureSaveData made it

void SetFileSize(CPU& c) {  // (FileHandle, s64 size)
    auto file = open_file(c.x[0]);
    if (!file) {
        c.x[0] = kTargetNotFound;
        return;
    }
    std::lock_guard lk(g_fs);
    if (!file->f) {  // the game image is read only
        c.x[0] = kTargetNotFound;
        return;
    }
    std::fflush(file->f);
#if defined(_WIN32)
    bool ok = _chsize_s(_fileno(file->f), int64_t(c.x[1])) == 0;
#else
    bool ok = ftruncate(fileno(file->f), off_t(c.x[1])) == 0;
#endif
    c.x[0] = ok ? kOk : kPathNotFound;
}

void DeleteDirectoryRecursively(CPU& c) {
    std::lock_guard lk(g_fs);
    fs::path p = resolve(cstr(c.x[0]));
    std::error_code ec;
    if (p.empty() || !fs::is_directory(p, ec)) {
        c.x[0] = kPathNotFound;
        return;
    }
    fs::remove_all(p, ec);
    c.x[0] = ec ? kPathNotFound : kOk;
}

}  // namespace

NX_HLE("_ZN2nn2fs22QueryMountRomCacheSizeEPm", QueryMountRomCacheSize);
NX_HLE("_ZN2nn2fs8MountRomEPKcPvm", MountRom);
NX_HLE("_ZN2nn2fs14EnsureSaveDataERKNS_7account3UidE", EnsureSaveData);
NX_HLE("_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE", MountSaveData);
NX_HLE("_ZN2nn2fs7UnmountEPKc", Unmount);
NX_HLE("_ZN2nn2fs10DeleteFileEPKc", DeleteFile);
NX_HLE("_ZN2nn2fs10CreateFileEPKcl", CreateFile);
NX_HLE("_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci", OpenFile);
NX_HLE("_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE", GetFileSize);
NX_HLE("_ZN2nn2fs15CreateDirectoryEPKc", CreateDirectory);
NX_HLE("_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc", GetEntryType);
NX_HLE("_ZN2nn2fs9CloseFileENS0_10FileHandleE", CloseFile);
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm", ReadFileOut);
NX_HLE("_ZN2nn2fs8ReadFileENS0_10FileHandleElPvm", ReadFile);
NX_HLE("_ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE", WriteFile);
NX_HLE("_ZN2nn2fs9FlushFileENS0_10FileHandleE", FlushFile);
NX_HLE("_ZN2nn2fs25EnableGlobalFileDataCacheEPvm", EnableGlobalFileDataCache);
NX_HLE("_ZN2nn2fs26DisableGlobalFileDataCacheEv", DisableGlobalFileDataCache);
NX_HLE("_ZN2nn2fs6CommitEPKc", Commit);
NX_HLE("_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci", OpenDirectory);
NX_HLE("_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl", ReadDirectory);
NX_HLE("_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE", CloseDirectory);
NX_HLE("_ZN2nn2fs22GetDirectoryEntryCountEPlNS0_15DirectoryHandleE", GetDirectoryEntryCount);
NX_HLE("_ZN2nn2fs20OpenCacheStorageListEPNS0_22CacheStorageListHandleE", OpenCacheStorageList);
NX_HLE("_ZN2nn2fs20ReadCacheStorageListEPiPNS0_16CacheStorageInfoENS0_22CacheStorageListHandleEi", ReadCacheStorageList);
NX_HLE("_ZN2nn2fs21CloseCacheStorageListENS0_22CacheStorageListHandleE", CloseCacheStorageList);
NX_HLE("_ZN2nn2fs18CreateCacheStorageEill", CreateCacheStorage);
NX_HLE("_ZN2nn2fs18DeleteCacheStorageEi", DeleteCacheStorage);
NX_HLE("_ZN2nn2fs17MountCacheStorageEPKci", MountCacheStorage);
NX_HLE("_ZN2nn2fs8MountRomEPKc", MountRom);
NX_HLE("_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvmRKNS0_10ReadOptionE", ReadFileOut);
NX_HLE("_ZN2nn2fs18IsSaveDataExistingERKNS_7account3UidE", IsSaveDataExisting);
NX_HLE("_ZN2nn2fs11SetFileSizeENS0_10FileHandleEl", SetFileSize);
NX_HLE("_ZN2nn2fs26DeleteDirectoryRecursivelyEPKc", DeleteDirectoryRecursively);

void log_recent_files() {
    std::unique_lock lk(g_recent_lock, std::try_to_lock);
    if (!lk.owns_lock()) return;
    log("  last file opens (newest last; thread = host thread id):");
    for (uint64_t k = 0; k < kRecentOps; k++) {
        const RecentOp& r = g_recent[(g_recent_seq + k) % kRecentOps];
        if (r.seq) log("    #%llu thread %lld  %s", (unsigned long long)r.seq, (long long)r.thread, r.text);
    }
}

void add_virtual_file(const std::string& path, std::string data) {
    std::lock_guard lk(g_fs);
    g_virtual[virtual_key(fs::u8path(path))] = std::move(data);
}

std::string read_game_file(const std::string& relative_to_romfs) {
    {
        std::lock_guard lk(g_fs);
        if (fs::path mp = mod_file(game_image_path(relative_to_romfs)); !mp.empty()) {
            if (FILE* f = plat::fopen_utf8(utf8(mp), "rb")) {
                std::string s;
                char buf[65536];
                size_t n;
                while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
                std::fclose(f);
                return s;
            }
        }
    }
    if (const nxi::GameImage* img = game_image()) {
        const nxi::GameImage::Entry* e = img->find(game_image_path(relative_to_romfs));
        if (!e || e->dir) return {};
        std::string s(size_t(e->size), '\0');
        s.resize(size_t(img->read(*e, 0, s.data(), e->size)));
        return s;
    }
    FILE* f = plat::fopen_utf8(utf8(data_root() / "extract" / "romfs" / fs::u8path(relative_to_romfs)), "rb");
    if (!f) return {};
    std::string s;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    std::fclose(f);
    return s;
}

}  // namespace nx
