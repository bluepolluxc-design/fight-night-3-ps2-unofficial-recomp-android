#pragma once
// Reads files straight out of a PS2 disc image (ISO 9660). Needs only a file descriptor, so it works with
// whatever file the player picks (phone storage or SD card). Read-only; safe to use from several threads.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

class IsoReader
{
public:
    struct Entry
    {
        std::string name; // full path with '/', upper case, without ";1"
        uint32_t lba = 0;
        uint64_t size = 0;
        bool folder = false;
    };

    // "" when the image could be opened, otherwise what is wrong.
    std::string open(int fd)
    {
        m_fd = fd;
        m_files.clear();
        struct stat st{};
        if (fstat(fd, &st) != 0)
            return "the file could not be opened";
        m_fileSize = static_cast<uint64_t>(st.st_size);
        uint8_t pvd[kSector];
        if (!readAt(16ull * kSector, pvd, kSector) || pvd[0] != 1 || std::memcmp(pvd + 1, "CD001", 5) != 0)
            return "this is not a disc image";
        m_discSize = static_cast<uint64_t>(le32(pvd + 80)) * kSector;
        if (!walk(le32(pvd + 156 + 2), le32(pvd + 156 + 10), "", 0))
            return "the list of files in the image is damaged";
        return "";
    }

    uint64_t fileSize() const { return m_fileSize; }
    uint64_t discSize() const { return m_discSize; } // what the image says it should be
    const std::map<std::string, Entry> &files() const { return m_files; }

    const Entry *find(std::string path) const
    {
        for (char &c : path)
            c = c == '\\' ? '/' : static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        path = path.substr(0, path.find(';'));
        while (!path.empty() && path[0] == '/')
            path.erase(0, 1);
        const auto it = m_files.find(path);
        return it == m_files.end() ? nullptr : &it->second;
    }

    // Returns the number of bytes read, less than asked at the end of the file.
    size_t read(const Entry &e, uint64_t offset, void *out, size_t size) const
    {
        if (offset >= e.size)
            return 0;
        size = static_cast<size_t>(std::min<uint64_t>(size, e.size - offset));
        return readAt(static_cast<uint64_t>(e.lba) * kSector + offset, out, size) ? size : 0;
    }

    bool readAt(uint64_t offset, void *out, size_t size) const
    {
        auto *p = static_cast<uint8_t *>(out);
        while (size != 0)
        {
            const ssize_t n = pread64(m_fd, p, size, static_cast<off64_t>(offset));
            if (n <= 0)
                return false;
            p += n;
            offset += static_cast<uint64_t>(n);
            size -= static_cast<size_t>(n);
        }
        return true;
    }

private:
    static constexpr uint32_t kSector = 2048;
    int m_fd = -1;
    uint64_t m_fileSize = 0, m_discSize = 0;
    std::map<std::string, Entry> m_files;

    static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }

    bool walk(uint32_t lba, uint32_t size, const std::string &prefix, int depth)
    {
        if (depth > 8 || size > (8u << 20) || m_files.size() > 200000u)
            return false;
        std::vector<uint8_t> dir((size + kSector - 1u) / kSector * kSector);
        if (!readAt(static_cast<uint64_t>(lba) * kSector, dir.data(), dir.size()))
            return false;
        Entry *open = nullptr; // a file in several parts continues in the next record
        for (size_t pos = 0; pos + 34u <= dir.size();)
        {
            const uint8_t *r = dir.data() + pos;
            const size_t length = r[0];
            if (length == 0)
            {
                pos = (pos / kSector + 1u) * kSector; // records do not cross sectors
                continue;
            }
            const size_t nameLength = r[32];
            if (length < 34u || pos + length > dir.size() || 33u + nameLength > length)
                return false;
            pos += length;
            if (nameLength == 1u && r[33] <= 1u)
                continue; // "." and ".."
            const uint32_t entryLba = le32(r + 2), entrySize = le32(r + 10);
            const bool folder = (r[25] & 2u) != 0u, more = (r[25] & 0x80u) != 0u;
            if (open)
            {
                open->size += entrySize;
                open = more ? open : nullptr;
                continue;
            }
            std::string name(reinterpret_cast<const char *>(r + 33), nameLength);
            name = name.substr(0, name.find(';'));
            if (!name.empty() && name.back() == '.')
                name.pop_back();
            for (char &c : name)
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            const std::string path = prefix + name;
            Entry &e = m_files[path];
            e = {path, entryLba, entrySize, folder};
            if (folder)
            {
                if (!walk(entryLba, entrySize, path + "/", depth + 1))
                    return false;
            }
            else if (more)
                open = &e;
        }
        return true;
    }
};
