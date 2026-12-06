#include "game_package.h"
#include "fs_utils.h"
#include "sha256.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <wmmintrin.h>

namespace scbw_ep {
using orbis_provisioner::Sha256;

namespace {
using Block = std::array<uint8_t, 4096>;
using File = std::unique_ptr<FILE, decltype(&fclose)>;

struct Aes {
    __m128i keys[11];
    template<int round> static __m128i expand(__m128i k) {
        auto a = _mm_shuffle_epi32(_mm_aeskeygenassist_si128(k, round), 255);
        for (int i = 0; i < 3; ++i) k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
        return _mm_xor_si128(k, a);
    }
    explicit Aes(const uint8_t* key) {
        keys[0] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key));
        keys[1] = expand<1>(keys[0]);  keys[2] = expand<2>(keys[1]);
        keys[3] = expand<4>(keys[2]);  keys[4] = expand<8>(keys[3]);
        keys[5] = expand<16>(keys[4]); keys[6] = expand<32>(keys[5]);
        keys[7] = expand<64>(keys[6]); keys[8] = expand<128>(keys[7]);
        keys[9] = expand<27>(keys[8]); keys[10] = expand<54>(keys[9]);
    }
    __m128i encrypt(__m128i v) const {
        v = _mm_xor_si128(v, keys[0]);
        for (int i = 1; i < 10; ++i) v = _mm_aesenc_si128(v, keys[i]);
        return _mm_aesenclast_si128(v, keys[10]);
    }
};

void encrypt_sector(Block& b, uint64_t index, const Aes& data, const Aes& tweak) {
    auto t = tweak.encrypt(_mm_cvtsi64_si128(static_cast<long long>(index)));
    for (size_t i = 0; i < b.size(); i += 16) {
        auto* p = reinterpret_cast<__m128i*>(b.data() + i);
        _mm_storeu_si128(p, _mm_xor_si128(t, data.encrypt(_mm_xor_si128(t, _mm_loadu_si128(p)))));
        const auto carry = _mm_srli_epi64(t, 63);
        const auto reduce = _mm_set_epi64x(0, 0x87 * _mm_cvtsi128_si32(_mm_srli_si128(carry, 8)));
        t = _mm_xor_si128(_mm_slli_epi64(t, 1), _mm_xor_si128(_mm_slli_si128(carry, 8), reduce));
    }
}
} // namespace

bool Recipe::read(FILE* f) {
    char magic[8];
    return f && fread(magic, 1, 8, f) == 8 && memcmp(magic, "SCBWPKG1", 8) == 0 &&
           fread(&size, 8, 1, f) == 1 && fread(&pfs, 8, 1, f) == 1 && pfs < size &&
           fread(digest, 1, 32, f) == 32 && fread(key, 1, 32, f) == 32;
}

bool Recipe::matches(const std::string& path) const {
    uint64_t len = 0;
    std::string hex;
    return orbis_provisioner::GetFileSize(path, len) && len == size &&
           Sha256::HashFileHex(path, hex) && hex == Sha256::HexEncode(digest);
}

bool Recipe::assemble(FILE* recipe, const std::string& eboot_path,
                      const std::string& dest_path,
                      const std::function<void(double)>& progress) const {
    if (!orbis_provisioner::EnsureParentDirectory(dest_path)) return false;
    File eboot(fopen(eboot_path.c_str(), "rb"), fclose);
    if (!eboot) return false;

    const std::string tmp = dest_path + ".part";
    File out(fopen(tmp.c_str(), "wb"), fclose);
    if (!out) return false;

    const Aes data_aes(key), tweak_aes(key + 16);
    Sha256 hash;
    uint64_t pos = 0;
    bool ok = true;

    while (ok && pos < size) {
        const int kind = fgetc(recipe);
        uint64_t length = 0;
        if (kind < 0 || kind > 1 || fread(&length, 8, 1, recipe) != 1 || length > size - pos) {
            ok = false;
            break;
        }
        FILE* payload = (kind == 1) ? eboot.get() : nullptr;
        for (uint64_t n = 0; n < length;) {
            Block b{};
            const size_t take = std::min<uint64_t>(length - n, b.size());
            size_t written = take;
            if (kind == 0) {
                ok = (fread(b.data(), 1, take, recipe) == take);
            } else {
                if (pos < pfs || (pos - pfs) % 4096 != 0 || size - pos < 4096) {
                    ok = false;
                    break;
                }
                ok = (fread(b.data(), 1, take, payload) == take);
                encrypt_sector(b, (pos - pfs) / 4096, data_aes, tweak_aes);
                written = b.size();
            }
            if (!ok || fwrite(b.data(), 1, written, out.get()) != written) {
                ok = false;
                break;
            }
            hash.Update(b.data(), written);
            n += take;
            pos += written;
            if (progress && (pos & 0xfffff) == 0) progress(double(pos) / double(size));
        }
        if (ok && payload && fgetc(payload) != EOF) ok = false;
    }

    const bool closed = (fclose(out.release()) == 0);
    ok = ok && closed && pos == size && fgetc(recipe) == EOF &&
         hash.FinalHex() == Sha256::HexEncode(digest);
    if (ok) ok = (rename(tmp.c_str(), dest_path.c_str()) == 0);
    if (!ok) remove(tmp.c_str());
    return ok;
}

} // namespace scbw_ep
