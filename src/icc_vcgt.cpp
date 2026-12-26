#include "icc_vcgt.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace {

uint16_t read_u16_be(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t read_u32_be(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

double read_s15fixed16_be(const uint8_t* p) {
    int32_t raw = static_cast<int32_t>(read_u32_be(p));
    return static_cast<double>(raw) / 65536.0;
}

uint16_t to_u16(double v) {
    v = std::clamp(v, 0.0, 1.0);
    return static_cast<uint16_t>(std::lround(v * 65535.0));
}

} // namespace

std::vector<uint16_t> VcgtCurve::resample(uint32_t target_size) const {
    if (target_size < 2) {
        throw std::runtime_error("Invalid hardware gamma table size");
    }

    std::vector<uint16_t> out(static_cast<size_t>(target_size) * 3);

    for (size_t ch = 0; ch < 3; ++ch) {
        uint16_t* dst = out.data() + ch * target_size;

        if (type == Type::Identity) {
            for (uint32_t i = 0; i < target_size; ++i) {
                double x = static_cast<double>(i) / static_cast<double>(target_size - 1);
                dst[i] = to_u16(x);
            }
        } else if (type == Type::Formula) {
            const auto& f = formula[ch];
            for (uint32_t i = 0; i < target_size; ++i) {
                double x = static_cast<double>(i) / static_cast<double>(target_size - 1);
                double y = f.min + (f.max - f.min) * std::pow(x, f.gamma);
                dst[i] = to_u16(y);
            }
        } else {
            const auto& src = channels[ch];
            const size_t src_n = src.size();
            for (uint32_t i = 0; i < target_size; ++i) {
                double pos = (static_cast<double>(i) * static_cast<double>(src_n - 1)) /
                             static_cast<double>(target_size - 1);
                size_t lo = static_cast<size_t>(std::floor(pos));
                size_t hi = std::min(lo + 1, src_n - 1);
                double frac = pos - static_cast<double>(lo);
                double y = src[lo] * (1.0 - frac) + src[hi] * frac;
                dst[i] = to_u16(y);
            }
        }
    }

    return out;
}

VcgtCurve load_icc_vcgt(const std::string& path) {
    if (path == "linear" || path == "identity") {
        VcgtCurve curve;
        curve.type = VcgtCurve::Type::Identity;
        curve.source_info = "linear identity";
        return curve;
    }

    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        throw std::runtime_error("Cannot open ICC file: " + path);
    }

    const std::streamsize file_size = file.tellg();
    if (file_size < 132) {
        throw std::runtime_error("File is too small to be an ICC profile: " + path);
    }

    std::vector<uint8_t> data(static_cast<size_t>(file_size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(data.data()), file_size)) {
        throw std::runtime_error("Failed to read ICC file: " + path);
    }

    if (std::memcmp(data.data() + 36, "acsp", 4) != 0) {
        throw std::runtime_error("Missing 'acsp' ICC signature: " + path);
    }

    const uint32_t tag_count = read_u32_be(data.data() + 128);
    if (132ULL + static_cast<uint64_t>(tag_count) * 12ULL > data.size()) {
        throw std::runtime_error("Corrupted ICC tag table: " + path);
    }

    uint32_t vcgt_off = 0;
    uint32_t vcgt_size = 0;
    bool found = false;

    for (uint32_t i = 0; i < tag_count; ++i) {
        const uint8_t* entry = data.data() + 132 + static_cast<size_t>(i) * 12;
        if (std::memcmp(entry, "vcgt", 4) == 0) {
            vcgt_off = read_u32_be(entry + 4);
            vcgt_size = read_u32_be(entry + 8);
            found = true;
            break;
        }
    }

    if (!found) {
        throw std::runtime_error("ICC profile does not contain a 'vcgt' tag: " + path);
    }
    if (static_cast<uint64_t>(vcgt_off) + vcgt_size > data.size() || vcgt_size < 12) {
        throw std::runtime_error("Invalid 'vcgt' tag bounds in: " + path);
    }

    const uint8_t* vcgt = data.data() + vcgt_off;
    if (std::memcmp(vcgt, "vcgt", 4) != 0) {
        throw std::runtime_error("Invalid 'vcgt' tag type signature in: " + path);
    }

    const uint32_t gamma_type = read_u32_be(vcgt + 8);
    VcgtCurve curve;

    if (gamma_type == 0) {
        // Table-based VCGT
        if (vcgt_size < 18) {
            throw std::runtime_error("Truncated 'vcgt' table header in: " + path);
        }
        const uint16_t n_channels = read_u16_be(vcgt + 12);
        const uint16_t n_entries = read_u16_be(vcgt + 14);
        const uint16_t entry_size = read_u16_be(vcgt + 16);

        if (n_channels != 3 || n_entries < 2 || (entry_size != 1 && entry_size != 2)) {
            throw std::runtime_error("Unsupported 'vcgt' table format in: " + path);
        }

        const uint64_t needed = 18ULL + static_cast<uint64_t>(n_channels) * n_entries * entry_size;
        if (needed > vcgt_size) {
            throw std::runtime_error("Truncated 'vcgt' table data in: " + path);
        }

        curve.type = VcgtCurve::Type::Table;
        const uint8_t* ptr = vcgt + 18;
        const double max_val = (entry_size == 2) ? 65535.0 : 255.0;

        for (size_t ch = 0; ch < 3; ++ch) {
            curve.channels[ch].resize(n_entries);
            for (uint16_t i = 0; i < n_entries; ++i) {
                uint16_t raw = (entry_size == 2) ? read_u16_be(ptr) : *ptr;
                ptr += entry_size;
                curve.channels[ch][i] = static_cast<double>(raw) / max_val;
            }
        }
        curve.source_info = "vcgt table 3x" + std::to_string(n_entries) +
                            " (" + std::to_string(entry_size * 8) + "-bit)";
    } else if (gamma_type == 1) {
        // Formula-based VCGT (3 channels x {gamma, min, max} as s15Fixed16)
        if (vcgt_size < 48) {
            throw std::runtime_error("Truncated 'vcgt' formula data in: " + path);
        }
        curve.type = VcgtCurve::Type::Formula;
        const uint8_t* ptr = vcgt + 12;
        for (size_t ch = 0; ch < 3; ++ch) {
            curve.formula[ch].gamma = read_s15fixed16_be(ptr);
            curve.formula[ch].min = read_s15fixed16_be(ptr + 4);
            curve.formula[ch].max = read_s15fixed16_be(ptr + 8);
            ptr += 12;
        }
        curve.source_info = "vcgt formula";
    } else {
        throw std::runtime_error("Unknown 'vcgt' type (" + std::to_string(gamma_type) + ") in: " + path);
    }

    return curve;
}
