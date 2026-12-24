// GA10x firmware from the local NVIDIA 620.73.04 distribution. The signed module
// pins exact byte counts and SHA-512 digests, independently of the boot volume.
#include "../module.hpp"
#include "bridge.h"
#include "port.h"
#include <optional/monocypher-ed25519.h>

using namespace neko;

namespace {
struct Image {
    const char* path;
    bool gsp;
    uint32_t size;
    const char* digest;
};
constexpr Image images[] = {
    {"/lib/firmware/nvidia/620.73.04/gsp_ga10x.bin", true, 18278552,
     "\x9c\xf4\x14\x8a\xeb\x56\xb6\x32\xd6\xb5\xb1\x15\x5c\xd3\x6d\xcc"
     "\x7b\x2a\x2d\x08\xcc\x3c\x5d\x40\x6d\xc7\xb9\x66\xf1\xcc\x51\x25"
     "\xd6\xaa\x1d\x20\xc4\xc3\x88\x70\x48\xa0\x95\x9c\x4f\x3c\x4a\x2b"
     "\x72\xdc\xfb\xf8\x6e\x46\xe7\xe0\xf3\xf5\x99\xfc\x5d\xb4\xfc\x97"},
    {"/lib/firmware/nvidia/620.73.04/ucodes_ga10x.bin", false, 56128512,
     "\xbf\x5c\x38\x30\x1f\xd8\x84\x57\x63\xc3\x25\x90\x33\x34\x8d\xb4"
     "\x67\x3c\x0d\x8a\xc4\x75\x94\x93\xf1\x05\xd5\xee\xe6\x8f\xd8\x9c"
     "\x57\x0e\xd5\x58\x62\x86\x64\x1f\x5e\xf2\x87\x9a\x31\xc3\x6a\x3b"
     "\x83\xc8\x7f\x48\xe4\x92\x4c\x17\xec\xce\xd3\x30\xa2\x10\x90\xb5"},
};

void* read_image(const Image& image) {
    vfs::File* file = nullptr;
    if (vfs::open(image.path, vfs::kRead, file) < 0) return nullptr;
    vfs::Stat st{};
    uint8_t* data = nullptr;
    if (!vfs::fstat(file, st) && st.type == vfs::Type::File && st.size == image.size)
        data = static_cast<uint8_t*>(heap::alloc(image.size));
    uint32_t offset = 0;
    while (data && offset < image.size) {
        int64_t n = vfs::read(file, data + offset, image.size - offset);
        if (n <= 0) break;
        offset += uint32_t(n);
    }
    vfs::close(file);
    if (!data) return nullptr;
    if (offset == image.size) {
        uint8_t digest[64];
        crypto_sha512(digest, data, image.size);
        if (!mem::compare(digest, image.digest, sizeof(digest))) {
            if (!image.gsp) return data;
            // The portable NVIDIA ELF reader only receives the verified snapshot.
            auto bytes = neko_nv_gsp_image_size(data, image.size);
            if (bytes) {
                term::write("[nvidia] GSP version matches RM, GA10x image bytes ");
                term::write_dec(bytes);
                term::write("\n");
                return data;
            }
        }
    }
    heap::free(data);
    return nullptr;
}
} // namespace

extern "C" const void* neko_nv_read_firmware(const char* path, uint32_t* size) {
    *size = 0;
    for (const auto& image : images) {
        if (!str::equals(image.path, path)) continue;
        void* data = read_image(image);
        if (data) *size = image.size;
        term::write("[nvidia] ");
        term::write(path);
        term::write(data ? " verified\n" : " unavailable or invalid\n");
        return data;
    }
    return nullptr;
}

extern "C" void neko_nv_free_firmware(const void* data) {
    heap::free(const_cast<void*>(data));
}
