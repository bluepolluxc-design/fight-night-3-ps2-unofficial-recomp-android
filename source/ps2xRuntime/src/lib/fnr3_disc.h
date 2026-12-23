#pragma once
// FNR3-DISC: all of the game's files straight from the player's disc image; nothing has to be unpacked.
// When it is on, cdRoot and cdImage are the same path, and "<image>/ANIM/ANIBFE.BIN" is a file inside the image.
// On Android the image is a file descriptor (PS2X_DISC_FD), because the app may only touch the file the player picked.
// Implemented in ps2_vfs.cpp.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace fnr3disc
{
    struct File
    {
        uint64_t offset = 0; // in the image
        uint64_t size = 0;
        bool folder = false;
        std::filesystem::path path;
    };

    // fd >= 0: use that descriptor and only name it after `image`. Returns "" or what went wrong.
    std::string open(const std::filesystem::path &image, int fd);
    bool enabled();
    // Also finds the image itself. Upper and lower case do not matter.
    bool find(const std::filesystem::path &path, File &file);
    // By file name alone, as the folder version does when the game asks for a path that is not on the disc.
    bool findByName(const std::string &name, File &file);
    // Bytes read; less than asked only at the end of the file or after an error.
    size_t read(const File &file, uint64_t offset, void *out, size_t size);
}
