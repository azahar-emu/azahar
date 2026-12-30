// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <limits>
#include <optional>
#include <unordered_map>
#include "common/vector_math.h"
#include "video_core/pica/packed_attribute.h"
#include "video_core/pica_types.h"

namespace Pica {

constexpr u32 MAX_PROGRAM_CODE_LENGTH = 4096;
constexpr u32 MAX_SWIZZLE_DATA_LENGTH = 4096;

using ProgramCode = std::array<u32, MAX_PROGRAM_CODE_LENGTH>;
using SwizzleData = std::array<u32, MAX_SWIZZLE_DATA_LENGTH>;

struct Uniforms {
    alignas(16) std::array<Common::Vec4<f24>, 96> f;
    /// Indexed reads of f at 96 to 127 return NaN (0xFFFFFF).
    std::array<Common::Vec4<f24>, 32> f_past_end = MakeNaNs();
    std::array<bool, 16> b;
    std::array<Common::Vec4<u8>, 4> i;

    static std::size_t GetFloatUniformOffset(u32 index) {
        return offsetof(Uniforms, f) + index * sizeof(Common::Vec4<f24>);
    }

    static std::size_t GetBoolUniformOffset(u32 index) {
        return offsetof(Uniforms, b) + index * sizeof(bool);
    }

    static std::size_t GetIntUniformOffset(u32 index) {
        return offsetof(Uniforms, i) + index * sizeof(Common::Vec4<u8>);
    }

private:
    static constexpr std::array<Common::Vec4<f24>, 32> MakeNaNs() {
        const f24 nan = f24::FromFloat32(std::numeric_limits<float>::quiet_NaN());
        std::array<Common::Vec4<f24>, 32> nans{};
        for (auto& vec : nans) {
            vec = {nan, nan, nan, nan};
        }
        return nans;
    }

    friend class boost::serialization::access;
    template <class Archive>
    void serialize(Archive& ar, const u32 file_version) {
        ar & f;
        ar & b;
        ar & i;
    }
};

static_assert(offsetof(Uniforms, f_past_end) == offsetof(Uniforms, f) + sizeof(Uniforms::f));

struct ShaderRegs;

/**
 * This structure contains the state information common for all shader units such as uniforms.
 * The geometry shaders has a unique configuration so when enabled it has its own setup.
 */
struct ShaderSetup {
private:
    void MakeProgramCodeDirty() {
        program_code_hash_dirty = true;
        if (has_masked_bool_cache) {
            masked_bool_cache.clear();
            last_masked_bool_valid = false;
            has_masked_bool_cache = false;
        }
        // program_code_pending_fixup = true;
        // has_fixup = false;
    }

    void MakeSwizzleDataDirty() {
        swizzle_data_hash_dirty = true;
    }

public:
    explicit ShaderSetup();
    ~ShaderSetup();

    void WriteUniformBoolReg(u32 value);

    void WriteUniformIntReg(u32 index, const Common::Vec4<u8> values);

    std::optional<u32> WriteUniformFloatReg(ShaderRegs& config, u32 value);

    struct UniformWriteRange {
        u32 first_index;
        u32 count;
    };
    std::optional<UniformWriteRange> WriteUniformFloatRegRange(ShaderRegs& config,
                                                               const u32* values, u32 count);

    u64 GetProgramCodeHash();

    u64 GetSwizzleDataHash();

    u16 MaskBoolUniforms(u32 main_offset, u16 bool_uniforms);

    void DoProgramCodeFixup();

    inline void UpdateProgramCode(size_t offset, u32 value) {
        u32& inst = program_code[offset];
        u32 old = inst;

        if (old == value)
            return;

        inst = value;
        if (!program_code_hash_dirty || has_masked_bool_cache) {
            MakeProgramCodeDirty();
        }
        if ((offset + 1) > biggest_program_size) {
            biggest_program_size = offset + 1;
        }
    }

    void UpdateProgramCodeRange(size_t offset, const u32* __restrict values, u32 count);

    void UpdateProgramCode(const ProgramCode& other, u32 other_size = MAX_PROGRAM_CODE_LENGTH) {
        program_code = other;
        biggest_program_size = std::max(biggest_program_size, other_size);
        MakeProgramCodeDirty();
    }

    inline void UpdateSwizzleData(size_t offset, u32 value) {
        u32& data = swizzle_data[offset];
        u32 old = data;

        if (old == value)
            return;

        data = value;
        if (!swizzle_data_hash_dirty) {
            MakeSwizzleDataDirty();
        }
        if ((offset + 1) > biggest_swizzle_size) {
            biggest_swizzle_size = offset + 1;
        }
    }

    void UpdateSwizzleDataRange(size_t offset, const u32* __restrict values, u32 count);

    void UpdateSwizzleData(const SwizzleData& other, u32 other_size = MAX_SWIZZLE_DATA_LENGTH) {
        swizzle_data = other;
        biggest_swizzle_size = std::max(biggest_swizzle_size, other_size);
        MakeSwizzleDataDirty();
    }

    const ProgramCode& GetProgramCode() const {
        // return (has_fixup) ? program_code_fixup : program_code;
        return program_code;
    }

    const SwizzleData& GetSwizzleData() const {
        return swizzle_data;
    }

    u32 GetBiggestProgramSize() const {
        return biggest_program_size;
    }

    u32 GetBiggestSwizzleSize() const {
        return biggest_swizzle_size;
    }

    void SetRequiresShaderFixup(bool _requires_fixup) {
        // requires_fixup = _requires_fixup;
    }

public:
    Uniforms uniforms;
    PackedAttribute uniform_queue;
    u32 entry_point{};
    const void* cached_shader{};
    bool uniforms_dirty = true;

    // bool requires_fixup = false;
    // bool has_fixup = false;

private:
    ProgramCode program_code{};
    SwizzleData swizzle_data{};
    bool program_code_hash_dirty{true};
    bool swizzle_data_hash_dirty{true};
    u32 biggest_program_size = 0;
    u32 biggest_swizzle_size = 0;
    u64 program_code_hash{0};
    u64 swizzle_data_hash{0};
    std::unordered_map<u32, u16> masked_bool_cache;
    u32 last_masked_bool_key{0};
    u16 last_masked_bool_value{0};
    bool last_masked_bool_valid{false};
    bool has_masked_bool_cache{false};

    // ProgramCode program_code_fixup{};
    // bool program_code_pending_fixup{true};

    friend class boost::serialization::access;
    template <class Archive>
    void serialize(Archive& ar, const u32 file_version) {
        ar & uniforms;
        ar & uniform_queue;
        ar & program_code;
        ar & swizzle_data;
        ar & program_code_hash_dirty;
        ar & swizzle_data_hash_dirty;
        ar & biggest_program_size;
        ar & biggest_swizzle_size;
        ar & program_code_hash;
        ar & swizzle_data_hash;

        // ar & program_code_fixup;
        // ar & program_code_pending_fixup;
        // ar & requires_fixup;
        // ar & has_fixup;
        if (Archive::is_loading::value) {
            uniforms_dirty = true;
            masked_bool_cache.clear();
            last_masked_bool_valid = false;
            has_masked_bool_cache = false;
        }
    }
};

} // namespace Pica
