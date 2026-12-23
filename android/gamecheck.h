#pragma once
// Is this the player's own copy of the right game? The converted code only fits one exact version of it.
#include "iso_reader.h"
#include <chrono>
#include <cstdio>
namespace gamecheck
{
    constexpr const char *kProgram = "SLUS_213.83";
    constexpr uint64_t kProgramSize = 6571540u;
    constexpr const char *kProgramSha1 = "561b6099e51f3d802081d8c70f19339a9fe7055f";

    inline std::string sha1(const std::vector<uint8_t> &in)
    {
        std::vector<uint8_t> d(in);
        d.push_back(0x80);
        while (d.size() % 64u != 56u)
            d.push_back(0);
        const uint64_t bits = in.size() * 8ull;
        for (int i = 7; i >= 0; --i)
            d.push_back(static_cast<uint8_t>(bits >> (i * 8)));
        uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
        const auto rol = [](uint32_t v, int n) { return v << n | v >> (32 - n); };
        for (size_t p = 0; p < d.size(); p += 64u)
        {
            uint32_t w[80];
            for (int i = 0; i < 16; ++i)
                w[i] = static_cast<uint32_t>(d[p + i * 4]) << 24 | d[p + i * 4 + 1] << 16 | d[p + i * 4 + 2] << 8 | d[p + i * 4 + 3];
            for (int i = 16; i < 80; ++i)
                w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
            uint32_t a = h[0], b = h[1], c = h[2], e = h[4], f, k, dd = h[3];
            for (int i = 0; i < 80; ++i)
            {
                if (i < 20) f = (b & c) | (~b & dd), k = 0x5A827999u;
                else if (i < 40) f = b ^ c ^ dd, k = 0x6ED9EBA1u;
                else if (i < 60) f = (b & c) | (b & dd) | (c & dd), k = 0x8F1BBCDCu;
                else f = b ^ c ^ dd, k = 0xCA62C1D6u;
                const uint32_t t = rol(a, 5) + f + e + k + w[i];
                e = dd; dd = c; c = rol(b, 30); b = a; a = t;
            }
            h[0] += a; h[1] += b; h[2] += c; h[3] += dd; h[4] += e;
        }
        char s[41];
        std::snprintf(s, sizeof(s), "%08x%08x%08x%08x%08x", h[0], h[1], h[2], h[3], h[4]);
        return s;
    }

    // Copies the program to the app's own folder, unless it is there already. "" or what went wrong.
    inline std::string unpack(int fd, const std::string &path)
    {
        IsoReader iso;
        if (!iso.open(fd).empty())
            return "The game file cannot be read.";
        const IsoReader::Entry *program = iso.find(kProgram);
        if (!program || program->size != kProgramSize)
            return "The game's program was not found.";
        std::vector<uint8_t> code(static_cast<size_t>(program->size));
        if (iso.read(*program, 0, code.data(), code.size()) != code.size())
            return "The game file could not be read to the end.";
        if (FILE *f = std::fopen(path.c_str(), "rb"))
        {
            std::vector<uint8_t> old(code.size() + 1u);
            old.resize(std::fread(old.data(), 1, old.size(), f));
            std::fclose(f);
            if (old == code)
                return "";
        }
        FILE *f = std::fopen(path.c_str(), "wb");
        const bool good = f && std::fwrite(code.data(), 1, code.size(), f) == code.size();
        if (f && std::fclose(f) != 0)
            return "There is not enough free space on the phone.";
        return good ? "" : "There is not enough free space on the phone.";
    }

    // First line "OK" or "NO", then the text for the player.
    inline std::string check(int fd)
    {
        IsoReader iso;
        const std::string problem = iso.open(fd);
        if (!problem.empty())
            return "NO\nSorry, " + problem + ".\nPlease choose your Fight Night Round 3 (PS2) .iso file.";
        const IsoReader::Entry *program = iso.find(kProgram);
        if (!program)
        {
            std::string other;
            if (const IsoReader::Entry *cnf = iso.find("SYSTEM.CNF"))
            {
                std::string text(static_cast<size_t>(std::min<uint64_t>(cnf->size, 512u)), '\0');
                text.resize(iso.read(*cnf, 0, text.data(), text.size()));
                const size_t at = text.find("cdrom0:");
                if (at != std::string::npos)
                    for (size_t i = at + 7u; i < text.size() && text[i] != ';' && text[i] >= ' '; ++i)
                        if (text[i] != '\\')
                            other += text[i];
            }
            return "NO\nThis is a different disc" + (other.empty() ? std::string(".") : " (" + other + ").") +
                   "\nThe app needs the USA version for PS2: SLUS-21383.";
        }
        if (iso.fileSize() < iso.discSize())
        {
            char s[200];
            std::snprintf(s, sizeof(s), "NO\nIt is the right game, but the file is not complete: %.2f of %.2f GB.\nPlease copy it again.",
                          iso.fileSize() / 1e9, iso.discSize() / 1e9);
            return s;
        }
        std::vector<uint8_t> code(static_cast<size_t>(std::min<uint64_t>(program->size, 16u << 20)));
        if (iso.read(*program, 0, code.data(), code.size()) != code.size())
            return "NO\nThe file could not be read to the end. Please copy it again.";
        if (program->size != kProgramSize || sha1(code) != kProgramSha1)
            return "NO\nIt is the right game, but this copy has been changed.\nThe app needs an unchanged copy of the disc.";
        size_t files = 0;
        uint64_t bytes = 0;
        for (const auto &f : iso.files())
            if (!f.second.folder)
                ++files, bytes += f.second.size;
        char s[200];
        std::snprintf(s, sizeof(s), "OK\nFight Night Round 3 (USA) found and complete.\n%zu files, %.2f GB of game data", files, bytes / 1e9);
        return s;
    }

    // How fast this storage is. seed picks other places every time, so nothing comes from memory.
    inline std::string speed(int fd, uint32_t seed)
    {
        IsoReader iso;
        if (!iso.open(fd).empty())
            return "";
        using Clock = std::chrono::steady_clock;
        const auto seconds = [](Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); };
        std::vector<uint8_t> buffer(1u << 20);
        const uint64_t room = iso.fileSize() > (400ull << 20) ? iso.fileSize() - (400ull << 20) : 1u;
        uint64_t random = seed * 2654435761ull + 12345u;
        const auto next = [&]() { random = random * 6364136223846793005ull + 1442695040888963407ull; return random >> 16; };
        const uint64_t start = next() % room / 2048u * 2048u;
        auto t = Clock::now();
        for (uint32_t i = 0; i < 64u; ++i)
            if (!iso.readAt(start + i * static_cast<uint64_t>(buffer.size()), buffer.data(), buffer.size()))
                return "";
        const double stream = 64.0 * 1.048576 / seconds(t);
        double worst = 0, total = 0;
        for (int i = 0; i < 100; ++i)
        {
            t = Clock::now();
            if (!iso.readAt(next() % room / 2048u * 2048u, buffer.data(), 65536u))
                return "";
            const double ms = seconds(t) * 1000.0;
            total += ms;
            worst = std::max(worst, ms);
        }
        char s[200];
        std::snprintf(s, sizeof(s), "Reading: %.0f MB per second (the PS2 disc drive: about 5)\nSmall reads: %.1f ms on average, slowest %.0f ms", stream,
                      total / 100.0, worst);
        return s;
    }
}
