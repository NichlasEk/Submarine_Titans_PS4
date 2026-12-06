#pragma once
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>

namespace scbw_ep {

struct Recipe {
    uint64_t size = 0;
    uint64_t pfs = 0;
    uint8_t digest[32]{};
    uint8_t key[32]{};

    bool read(FILE* f);
    bool matches(const std::string& path) const;
    bool assemble(FILE* recipe, const std::string& eboot_path,
                  const std::string& dest_path,
                  const std::function<void(double)>& progress = {}) const;
};

} // namespace scbw_ep
