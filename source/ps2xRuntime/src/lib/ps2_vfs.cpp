#include "runtime/ps2_vfs.h"

#include "runtime/ps2_memory.h"
#include "runtime/ps2_rom_device.h"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

namespace
{
    class HostOpenFile final : public IPS2OpenFile
    {
    public:
        explicit HostOpenFile(FILE *file) : m_file(file) {}
        ~HostOpenFile() override
        {
            if (m_file)
                std::fclose(m_file);
        }

        int64_t read(void *destination, size_t size) override
        {
            if ((!destination && size != 0u) || !m_file)
                return -1;
            const size_t bytes = std::fread(destination, 1u, size, m_file);
            if (bytes < size && std::ferror(m_file))
            {
                std::clearerr(m_file);
                return -1;
            }
            return static_cast<int64_t>(bytes);
        }

        int64_t write(const void *source, size_t size) override
        {
            if ((!source && size != 0u) || !m_file)
                return -1;
            const size_t bytes = std::fwrite(source, 1u, size, m_file);
            if (bytes < size && std::ferror(m_file))
            {
                std::clearerr(m_file);
                return -1;
            }
            return static_cast<int64_t>(bytes);
        }

        int64_t seek(int64_t offset, int whence) override
        {
            if (!m_file || offset < std::numeric_limits<long>::min() || offset > std::numeric_limits<long>::max() || std::fseek(m_file, static_cast<long>(offset), whence) != 0)
                return -1;
            const long position = std::ftell(m_file);
            return position < 0 ? -1 : static_cast<int64_t>(position);
        }

    private:
        FILE *m_file = nullptr;
    };

    class MemoryOpenFile final : public IPS2OpenFile
    {
    public:
        explicit MemoryOpenFile(std::vector<uint8_t> bytes) : m_bytes(std::move(bytes)) {}

        int64_t read(void *destination, size_t size) override
        {
            if (!destination && size != 0u)
                return -1;
            const size_t available = m_position < m_bytes.size() ? m_bytes.size() - m_position : 0u;
            const size_t count = std::min(size, available);
            if (count != 0u)
                std::memcpy(destination, m_bytes.data() + m_position, count);
            m_position += count;
            return static_cast<int64_t>(count);
        }

        int64_t write(const void *, size_t) override
        {
            return -1;
        }

        int64_t seek(int64_t offset, int whence) override
        {
            int64_t base = 0;
            if (whence == SEEK_CUR)
                base = static_cast<int64_t>(m_position);
            else if (whence == SEEK_END)
                base = static_cast<int64_t>(m_bytes.size());
            else if (whence != SEEK_SET)
                return -1;

            const int64_t position = base + offset;
            if (position < 0 || static_cast<uint64_t>(position) > m_bytes.size())
                return -1;
            m_position = static_cast<size_t>(position);
            return position;
        }

    private:
        std::vector<uint8_t> m_bytes;
        size_t m_position = 0u;
    };

    const char *hostMode(uint32_t flags)
    {
        const bool read = (flags & PS2_FIO_O_RDONLY) != 0u || (flags & PS2_FIO_O_RDWR) == PS2_FIO_O_RDWR;
        const bool write = (flags & PS2_FIO_O_WRONLY) != 0u || (flags & PS2_FIO_O_RDWR) == PS2_FIO_O_RDWR;
        const bool create = (flags & PS2_FIO_O_CREAT) != 0u;
        const bool truncate = (flags & PS2_FIO_O_TRUNC) != 0u;
        const bool append = (flags & PS2_FIO_O_APPEND) != 0u;

        if (read && write)
        {
            if (truncate)
                return "w+b";
            if (append)
                return "a+b";
            return "r+b";
        }
        if (write)
        {
            if (append)
                return "ab";
            if (create || truncate)
                return "wb";
            return "r+b";
        }
        return "rb";
    }

    bool safeRelativePath(std::string_view suffix, std::filesystem::path &relative)
    {
        relative = std::filesystem::path(suffix).lexically_normal();
        if (relative.is_absolute() || relative.has_root_name())
            return false;
        for (const auto &part : relative)
        {
            if (part == "..")
                return false;
        }
        return true;
    }

    std::time_t toTimeT(std::filesystem::file_time_type value)
    {
        const auto systemValue = std::chrono::time_point_cast<std::chrono::system_clock::duration>(value - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
        return std::chrono::system_clock::to_time_t(systemValue);
    }
}

// ---- FNR3-DISC, see fnr3_disc.h ----
#include "fnr3_disc.h"
#include <cctype>
#include <map>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
namespace fnr3disc
{
    namespace
    {
        constexpr uint32_t kSector = 2048u;
        bool g_on = false;
        std::string g_root; // generic form, upper case
        uint64_t g_imageSize = 0;
        std::map<std::string, File> g_files; // "ANIM/ANIBFE.BIN"
        std::map<std::string, std::string> g_byName;
#if defined(_WIN32)
        HANDLE g_file = INVALID_HANDLE_VALUE;
#else
        int g_file = -1;
#endif

        std::string upper(std::string s)
        {
            for (char &c : s)
                c = c == '\\' ? '/' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            return s;
        }

        size_t readImage(uint64_t offset, void *out, size_t size)
        {
            auto *p = static_cast<uint8_t *>(out);
            size_t done = 0;
            while (done < size)
            {
#if defined(_WIN32)
                OVERLAPPED at{};
                at.Offset = static_cast<DWORD>(offset + done);
                at.OffsetHigh = static_cast<DWORD>((offset + done) >> 32);
                DWORD n = 0;
                const DWORD want = static_cast<DWORD>(std::min<size_t>(size - done, 64u << 20));
                if (!ReadFile(g_file, p + done, want, &n, &at) || n == 0)
                    break;
#else
                const ssize_t n = pread64(g_file, p + done, size - done, static_cast<off64_t>(offset + done));
                if (n <= 0)
                    break;
#endif
                done += static_cast<size_t>(n);
            }
            return done;
        }

        uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }

        bool walk(const std::filesystem::path &image, uint32_t lba, uint32_t size, const std::string &prefix, int depth)
        {
            if (depth > 8 || size > (8u << 20) || g_files.size() > 200000u)
                return false;
            std::vector<uint8_t> dir((static_cast<size_t>(size) + kSector - 1u) / kSector * kSector);
            if (readImage(static_cast<uint64_t>(lba) * kSector, dir.data(), dir.size()) != dir.size())
                return false;
            File *more = nullptr; // a large file goes on in the next record
            for (size_t pos = 0; pos + 34u <= dir.size();)
            {
                const uint8_t *r = dir.data() + pos;
                const size_t length = r[0];
                if (length == 0u)
                {
                    pos = (pos / kSector + 1u) * kSector;
                    continue;
                }
                const size_t nameLength = r[32];
                if (length < 34u || pos + length > dir.size() || 33u + nameLength > length)
                    return false;
                pos += length;
                if (nameLength == 1u && r[33] <= 1u)
                    continue; // this folder and the one above
                const uint32_t entryLba = le32(r + 2), entrySize = le32(r + 10);
                const bool folder = (r[25] & 2u) != 0u, goesOn = (r[25] & 0x80u) != 0u;
                if (more)
                {
                    more->size += entrySize;
                    more = goesOn ? more : nullptr;
                    continue;
                }
                std::string name(reinterpret_cast<const char *>(r + 33), nameLength);
                name = name.substr(0, name.find(';'));
                if (!name.empty() && name.back() == '.')
                    name.pop_back();
                const std::string path = prefix + name;
                File &f = g_files[upper(path)];
                f = {static_cast<uint64_t>(entryLba) * kSector, entrySize, folder, image / std::filesystem::path(path)};
                if (folder)
                {
                    if (!walk(image, entryLba, entrySize, path + "/", depth + 1))
                        return false;
                }
                else
                {
                    g_byName.emplace(upper(name), upper(path));
                    more = goesOn ? &f : nullptr;
                }
            }
            return true;
        }
    }

    std::string open(const std::filesystem::path &image, int fd)
    {
        g_on = false;
        g_files.clear();
        g_byName.clear();
#if defined(_WIN32)
        (void)fd;
        g_file = CreateFileW(image.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER size{};
        if (g_file == INVALID_HANDLE_VALUE || !GetFileSizeEx(g_file, &size))
            return "the disc image cannot be opened";
        g_imageSize = static_cast<uint64_t>(size.QuadPart);
#else
        g_file = fd >= 0 ? fd : ::open(image.c_str(), O_RDONLY | O_CLOEXEC);
        struct stat st{};
        if (g_file < 0 || fstat(g_file, &st) != 0)
            return "the disc image cannot be opened";
        g_imageSize = static_cast<uint64_t>(st.st_size);
#endif
        uint8_t pvd[kSector];
        if (readImage(16ull * kSector, pvd, kSector) != kSector || pvd[0] != 1u || std::memcmp(pvd + 1, "CD001", 5) != 0)
            return "it is not a disc image";
        if (!walk(image, le32(pvd + 158), le32(pvd + 166), "", 0))
            return "the folders in the disc image cannot be read";
        g_root = upper(image.generic_string());
        g_on = true;
        return "";
    }

    bool enabled() { return g_on; }

    bool find(const std::filesystem::path &path, File &file)
    {
        if (!g_on)
            return false;
        const std::string p = upper(path.generic_string());
        if (p.compare(0, g_root.size(), g_root) != 0)
            return false;
        if (p.size() == g_root.size())
        {
            file = {0u, g_imageSize, false, path};
            return true;
        }
        if (p[g_root.size()] != '/')
            return false;
        std::string rest = p.substr(g_root.size() + 1u);
        rest = rest.substr(0, rest.find(';'));
        while (!rest.empty() && rest.back() == '/')
            rest.pop_back();
        const auto it = g_files.find(rest);
        if (it == g_files.end())
            return false;
        file = it->second;
        return true;
    }

    bool findByName(const std::string &name, File &file)
    {
        const std::string n = upper(name);
        const auto it = g_byName.find(n.substr(0, n.find(';')));
        if (!g_on || it == g_byName.end())
            return false;
        file = g_files[it->second];
        return true;
    }

    size_t read(const File &file, uint64_t offset, void *out, size_t size)
    {
        if (offset >= file.size)
            return 0u;
        return readImage(file.offset + offset, out, static_cast<size_t>(std::min<uint64_t>(size, file.size - offset)));
    }
}

namespace
{
    class DiscOpenFile final : public IPS2OpenFile // FNR3-DISC
    {
    public:
        explicit DiscOpenFile(fnr3disc::File file) : m_file(std::move(file)) {}
        int64_t read(void *destination, size_t size) override
        {
            if (!destination && size != 0u)
                return -1;
            const size_t bytes = fnr3disc::read(m_file, m_position, destination, size);
            m_position += bytes;
            return static_cast<int64_t>(bytes);
        }
        int64_t write(const void *, size_t) override { return -1; }
        int64_t seek(int64_t offset, int whence) override
        {
            const int64_t base = whence == SEEK_CUR ? static_cast<int64_t>(m_position) : whence == SEEK_END ? static_cast<int64_t>(m_file.size) : 0;
            if ((whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) || base + offset < 0)
                return -1;
            m_position = static_cast<uint64_t>(base + offset);
            return base + offset;
        }

    private:
        fnr3disc::File m_file;
        uint64_t m_position = 0u;
    };
}

PS2Vfs::~PS2Vfs() = default;

int32_t PS2Vfs::open(std::string_view path, uint32_t flags, const PS2VfsMounts &mounts, const PS2RomDevice &rom)
{
    const ps2x::iop::ParsedPs2Path parsed = ps2x::iop::parsePs2Path(path);
    if (!parsed)
        return -1;

    std::unique_ptr<IPS2OpenFile> file;
    if (parsed.device == ps2x::iop::Ps2PathDevice::Rom0)
    {
        const uint32_t access = flags & PS2_FIO_O_RDWR;
        if (access != PS2_FIO_O_RDONLY || (flags & (PS2_FIO_O_CREAT | PS2_FIO_O_TRUNC)) != 0u)
            return -1;
        std::vector<uint8_t> bytes;
        if (!rom.readFile(parsed.path, bytes))
            return -1;
        file = std::make_unique<MemoryOpenFile>(std::move(bytes));
    }
    else
    {
        std::filesystem::path hostPath;
        if (!resolveHostPath(path, mounts, hostPath))
            return -1;

        fnr3disc::File discFile; // FNR3-DISC
        if (fnr3disc::find(hostPath, discFile))
        {
            if (discFile.folder || (flags & PS2_FIO_O_RDWR) != PS2_FIO_O_RDONLY || (flags & (PS2_FIO_O_CREAT | PS2_FIO_O_TRUNC)) != 0u)
                return -1;
            file = std::make_unique<DiscOpenFile>(discFile);
        }
        else
        {
        std::error_code existsError;
        const bool exists = std::filesystem::exists(hostPath, existsError);
        if (existsError || (exists && (flags & (PS2_FIO_O_CREAT | PS2_FIO_O_EXCL)) == (PS2_FIO_O_CREAT | PS2_FIO_O_EXCL)))
        {
            return -1;
        }

        FILE *stream = std::fopen(hostPath.string().c_str(), hostMode(flags));
        const uint32_t access = flags & PS2_FIO_O_RDWR;
        if (!stream && !exists && (flags & PS2_FIO_O_CREAT) != 0u &&
            access == PS2_FIO_O_RDWR &&
            (flags & (PS2_FIO_O_TRUNC | PS2_FIO_O_APPEND)) == 0u)
        {
            stream = std::fopen(hostPath.string().c_str(), "w+b");
        }
        if (!stream)
            return -1;
        file = std::make_unique<HostOpenFile>(stream);
        }
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_nextDescriptor < 3)
        m_nextDescriptor = 3;
    const int32_t descriptor = m_nextDescriptor++;
    m_descriptors.emplace(descriptor, OpenDescriptor{std::move(file), parsed.deviceName, std::string(path)});
    return descriptor;
}

int32_t PS2Vfs::close(int32_t descriptor)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_descriptors.erase(descriptor) == 1u ? 0 : -1;
}

int64_t PS2Vfs::read(int32_t descriptor, void *destination, size_t size)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_descriptors.find(descriptor);
    return found == m_descriptors.end() ? -1 : found->second.file->read(destination, size);
}

int64_t PS2Vfs::write(int32_t descriptor, const void *source, size_t size)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_descriptors.find(descriptor);
    return found == m_descriptors.end() ? -1 : found->second.file->write(source, size);
}

int64_t PS2Vfs::seek(int32_t descriptor, int64_t offset, int whence)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto found = m_descriptors.find(descriptor);
    return found == m_descriptors.end() ? -1 : found->second.file->seek(offset, whence);
}

bool PS2Vfs::stat(std::string_view path, const PS2VfsMounts &mounts, const PS2RomDevice &rom, PS2VfsStat &result) const
{
    result = {};
    const ps2x::iop::ParsedPs2Path parsed = ps2x::iop::parsePs2Path(path);
    if (!parsed)
        return false;
    if (parsed.device == ps2x::iop::Ps2PathDevice::Rom0)
    {
        if (!rom.fileSize(parsed.path, result.size))
            return false;
        result.readOnly = true;
        return true;
    }

    std::filesystem::path hostPath;
    if (!resolveHostPath(path, mounts, hostPath))
        return false;
    fnr3disc::File discFile; // FNR3-DISC
    if (fnr3disc::find(hostPath, discFile))
    {
        result.directory = discFile.folder;
        result.size = discFile.folder ? 0u : discFile.size;
        result.readOnly = true;
        return true;
    }
    std::error_code error;
    const auto status = std::filesystem::status(hostPath, error);
    if (error || !std::filesystem::exists(status))
        return false;
    result.directory = std::filesystem::is_directory(status);
    if (!result.directory)
    {
        result.size = std::filesystem::file_size(hostPath, error);
        if (error)
            return false;
    }
    const auto modified = std::filesystem::last_write_time(hostPath, error);
    if (!error)
        result.created = result.accessed = result.modified = toTimeT(modified);
    result.readOnly = (status.permissions() & std::filesystem::perms::owner_write) == std::filesystem::perms::none;
    return true;
}

bool PS2Vfs::resolveHostPath(std::string_view path, const PS2VfsMounts &mounts, std::filesystem::path &result) const
{
    result.clear();
    const ps2x::iop::ParsedPs2Path parsed = ps2x::iop::parsePs2Path(path);
    if (!parsed || parsed.device == ps2x::iop::Ps2PathDevice::Rom0)
        return false;
    if (parsed.device == ps2x::iop::Ps2PathDevice::NativeHost)
    {
        result = std::filesystem::path(parsed.path).lexically_normal();
        return !result.empty();
    }

    std::filesystem::path base;
    switch (parsed.device)
    {
    case ps2x::iop::Ps2PathDevice::Host:
        base = mounts.hostRoot;
        break;
    case ps2x::iop::Ps2PathDevice::Cdrom:
        base = mounts.cdRoot;
        break;
    case ps2x::iop::Ps2PathDevice::MemoryCard0:
        base = mounts.memoryCard0Root;
        break;
    default:
        return false;
    }
    std::filesystem::path relative;
    if (base.empty() || !safeRelativePath(parsed.path, relative))
        return false;
    result = (base / relative).lexically_normal();
    return true;
}

std::vector<PS2VfsDescriptorInfo> PS2Vfs::descriptors() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<PS2VfsDescriptorInfo> result;
    result.reserve(m_descriptors.size());
    for (const auto &[descriptor, entry] : m_descriptors)
        result.push_back({descriptor, entry.device, entry.path});
    return result;
}

// ---- FNR3-PROF: a test tool for the PC only. "prof N" in remote\debug.txt notes for N seconds, about 1000 times a second,
// where the five busiest threads are (with the chain of callers) and writes it to remote\prof.txt. Nothing runs unless asked. ----
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>
namespace
{
    constexpr int kProfFrames = 28;

    // The stack of one stopped thread, innermost first. Returns how many addresses were written.
    int fnr3ProfWalk(HANDLE thread, uint64_t *out)
    {
        CONTEXT ctx;
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (!GetThreadContext(thread, &ctx))
            return 0;
        int count = 0;
        out[count++] = ctx.Rip;
#if defined(_MSC_VER)
        __try
        {
#endif
            while (count < kProfFrames)
            {
                DWORD64 base = 0;
                PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(ctx.Rip, &base, nullptr);
                if (function == nullptr)
                {
                    ctx.Rip = *reinterpret_cast<const DWORD64 *>(ctx.Rsp);
                    ctx.Rsp += 8;
                }
                else
                {
                    PVOID handlerData = nullptr;
                    DWORD64 frame = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, function, &ctx, &handlerData, &frame, nullptr);
                }
                if (ctx.Rip < 0x10000u)
                    break;
                out[count++] = ctx.Rip;
            }
#if defined(_MSC_VER)
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
#endif
        return count;
    }

    struct Fnr3ProfThread
    {
        DWORD id;
        HANDLE handle;
        uint64_t before, after;
    };

    uint64_t fnr3ProfCpu(HANDLE thread) // in 100 ns
    {
        FILETIME created, exited, kernel, user;
        if (!GetThreadTimes(thread, &created, &exited, &kernel, &user))
            return 0;
        return ((static_cast<uint64_t>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime) +
               ((static_cast<uint64_t>(user.dwHighDateTime) << 32) | user.dwLowDateTime);
    }

    void fnr3ProfRun(unsigned seconds, const std::string &file)
    {
        std::vector<Fnr3ProfThread> threads;
        const DWORD self = GetCurrentThreadId(), process = GetCurrentProcessId();
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap != INVALID_HANDLE_VALUE)
        {
            THREADENTRY32 entry{};
            entry.dwSize = sizeof(entry);
            if (Thread32First(snap, &entry))
            {
                do
                {
                    if (entry.th32OwnerProcessID != process || entry.th32ThreadID == self)
                        continue;
                    HANDLE handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, entry.th32ThreadID);
                    if (handle != nullptr)
                        threads.push_back({entry.th32ThreadID, handle, 0, 0});
                } while (Thread32Next(snap, &entry));
            }
            CloseHandle(snap);
        }
        for (Fnr3ProfThread &t : threads)
            t.before = fnr3ProfCpu(t.handle);
        Sleep(500);
        for (Fnr3ProfThread &t : threads)
            t.after = fnr3ProfCpu(t.handle);
        std::sort(threads.begin(), threads.end(),
                  [](const Fnr3ProfThread &a, const Fnr3ProfThread &b) { return a.after - a.before > b.after - b.before; });
        const size_t used = threads.size() < 5u ? threads.size() : 5u;
        const size_t rounds = static_cast<size_t>(seconds) * 1000u;
        const size_t width = 2u + static_cast<size_t>(kProfFrames); // thread, count, addresses
        std::vector<uint64_t> data(rounds * used * width, 0u);
        size_t samples = 0;
        for (size_t i = 0; i < used; ++i)
            threads[i].before = fnr3ProfCpu(threads[i].handle);
        LARGE_INTEGER frequency, startCount, nowCount;
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&startCount);
        // No memory is asked for and nothing is printed inside this loop: a stopped thread may hold those locks.
        for (size_t round = 0; round < rounds; ++round)
        {
            for (size_t i = 0; i < used; ++i)
            {
                uint64_t *row = data.data() + samples * width;
                if (SuspendThread(threads[i].handle) == static_cast<DWORD>(-1))
                    continue;
                row[0] = i;
                row[1] = static_cast<uint64_t>(fnr3ProfWalk(threads[i].handle, row + 2));
                ResumeThread(threads[i].handle);
                ++samples;
            }
            const LONGLONG due = startCount.QuadPart + static_cast<LONGLONG>(round + 1u) * frequency.QuadPart / 1000;
            for (;;)
            {
                QueryPerformanceCounter(&nowCount);
                if (nowCount.QuadPart >= due)
                    break;
                Sleep(0);
            }
        }
        QueryPerformanceCounter(&nowCount);
        const double tookMs = static_cast<double>(nowCount.QuadPart - startCount.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart);
        for (size_t i = 0; i < used; ++i)
            threads[i].after = fnr3ProfCpu(threads[i].handle);
        if (FILE *out = std::fopen(file.c_str(), "w"))
        {
            std::fprintf(out, "window_ms %.0f samples %llu threads %llu\n", tookMs, static_cast<unsigned long long>(samples),
                         static_cast<unsigned long long>(used));
            for (size_t i = 0; i < used; ++i)
                std::fprintf(out, "T %llu id %lu cpu_ms %llu\n", static_cast<unsigned long long>(i), static_cast<unsigned long>(threads[i].id),
                             static_cast<unsigned long long>((threads[i].after - threads[i].before) / 10000u));
            HANDLE modules = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, process);
            if (modules != INVALID_HANDLE_VALUE)
            {
                MODULEENTRY32W module{};
                module.dwSize = sizeof(module);
                if (Module32FirstW(modules, &module))
                {
                    do
                    {
                        std::fprintf(out, "M %llx %lx %ls\n", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(module.modBaseAddr)),
                                     static_cast<unsigned long>(module.modBaseSize), module.szModule);
                    } while (Module32NextW(modules, &module));
                }
                CloseHandle(modules);
            }
            for (size_t s = 0; s < samples; ++s)
            {
                const uint64_t *row = data.data() + s * width;
                std::fprintf(out, "S %llu", static_cast<unsigned long long>(row[0]));
                for (uint64_t k = 0; k < row[1]; ++k)
                    std::fprintf(out, " %llx", static_cast<unsigned long long>(row[2u + k]));
                std::fputc('\n', out);
            }
            std::fclose(out);
        }
        for (Fnr3ProfThread &t : threads)
            CloseHandle(t.handle);
        std::fprintf(stderr, "[fnr3:prof] %llu samples in %.0f ms written\n", static_cast<unsigned long long>(samples), tookMs);
    }
}

void fnr3ProfStart(unsigned seconds, const char *path)
{
    static std::atomic<bool> s_busy{false};
    if (seconds == 0u || seconds > 60u || path == nullptr || s_busy.exchange(true))
        return;
    std::thread([seconds, file = std::string(path)]()
                {
                    fnr3ProfRun(seconds, file);
                    s_busy.store(false);
                })
        .detach();
}
#endif
