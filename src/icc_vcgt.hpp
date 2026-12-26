#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

struct VcgtCurve {
    enum class Type {
        Identity,
        Table,
        Formula,
    };

    Type type = Type::Identity;
    // Normalized [0.0, 1.0] LUT entries for R, G, B (when type == Table)
    std::array<std::vector<double>, 3> channels;
    // Formula parameters per channel (when type == Formula)
    struct FormulaParams {
        double gamma = 1.0;
        double min = 0.0;
        double max = 1.0;
    };
    std::array<FormulaParams, 3> formula{};

    std::string source_info;

    // Resamples to flat 3 * target_size uint16_t array: [R..., G..., B...]
    std::vector<uint16_t> resample(uint32_t target_size) const;
};

// Loads the 'vcgt' calibration tag from an ICC/ICM profile file.
// Special keywords "linear" or "identity" produce a linear ramp.
// Throws std::runtime_error on I/O or format errors.
VcgtCurve load_icc_vcgt(const std::string& path);
