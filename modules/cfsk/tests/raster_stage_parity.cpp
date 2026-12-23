// Every raster pipeline stage must give the same bits from its SSE2 build and its AVX2 build,
// including for denormals, |x| >= 2^31, infinities and NaN. A new stage fails here until it is listed.
#include "include/core/SkGraphics.h"
#include "include/core/SkSamplingOptions.h"
#include "modules/skcms/skcms.h"
#include "src/core/SkArenaAlloc.h"
#include "src/core/SkCpu.h"
#include "src/core/SkOpts.h"
#include "src/core/SkRasterPipeline.h"
#include "src/core/SkRasterPipelineContextUtils.h"
#include "src/core/SkRasterPipelineOpContexts.h"
#include "src/core/SkRasterPipelineOpList.h"
#include "src/shaders/SkPerlinNoiseShaderType.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace SkOpts { void Init_ml3(); }

namespace {
using Op = SkRasterPipelineOp;
using namespace SkRasterPipelineContexts;

constexpr int kLanes = 16;
constexpr int kRow = 3;
constexpr int kSlots = 48;
constexpr int kRounds = 400;

// One build of the stages: a copy of SkOpts' tables.
struct Machine {
    std::vector<SkOpts::StageFn> highp{std::begin(SkOpts::ops_highp), std::end(SkOpts::ops_highp)};
    std::vector<SkOpts::StageFn> lowp{std::begin(SkOpts::ops_lowp), std::end(SkOpts::ops_lowp)};
    SkOpts::StageFn endHighp = SkOpts::just_return_highp, endLowp = SkOpts::just_return_lowp;
    decltype(SkOpts::start_pipeline_highp) startHighp = SkOpts::start_pipeline_highp;
    decltype(SkOpts::start_pipeline_lowp) startLowp = SkOpts::start_pipeline_lowp;
    int highpLanes = static_cast<int>(SkOpts::raster_pipeline_highp_stride);
    int lowpLanes = static_cast<int>(SkOpts::raster_pipeline_lowp_stride);

    void run(bool low, int x, std::vector<SkRasterPipelineStage>& program) const {
        const int lanes = low ? lowpLanes : highpLanes;
        program.push_back({low ? endLowp : endHighp, nullptr});
        (low ? startLowp : startHighp)(x, kRow, x + lanes, kRow + 1, program.data(), {}, nullptr);
    }
};

// What a stage's context points at. Two copies with one seed start out equal.
struct Scratch {
    alignas(64) uint8_t pixels[(kRow + 1) * kLanes * 16];
    alignas(64) uint8_t image[16 * 16 * 16];
    alignas(64) float slots[kSlots * kLanes];
    float matrix[20], unit[kLanes], stops[12], factors[4][12], biases[4][12];
    uint16_t native[kLanes], lattice[4][256][2];
    uint8_t table[4][256];

    MemoryCtx memory{pixels, kLanes};
    EmbossCtx emboss{{pixels, kLanes}, {pixels + 128, kLanes}};
    GatherCtx gather{image, 16, 16.0f, 16.0f, {}};
    TablesCtx tables{table[0], table[1], table[2], table[3]};
    TileCtx tile{13.0f, 1 / 13.0f};
    DecalTileCtx decal{{}, 100.0f, 50.0f};
    CoordClampCtx clamp{-3.5f, 1.0f, 90.25f, 64.0f};
    GradientCtx fewStops{8, {}, {}, stops}, manyStops{12, {}, {}, stops};
    EvenlySpaced2StopGradientCtx twoStops{{.2f, -.7f, .33f, 0}, {.1f, .9f, .4f, 1}};
    Conical2PtCtx conical{{}, .7f, .3f};
    SamplerCtx sampler{};
    MipmapCtx mipmap{}, perspectiveMipmap{};
    PerlinNoiseCtx noise{}, stitchedNoise{};
    UniformColorCtx color{.1f, .25f, .7f, .9f, {26, 64, 179, 230}};
    skcms_TransferFunction srgb{2.4f, 1 / 1.055f, .055f / 1.055f, 1 / 12.92f, .04045f, 0, 0};
    skcms_TransferFunction inverse{1 / 2.4f, 1.13711f, -.0002f, 12.92f, .0031308f, -.055f, 0};
    skcms_TransferFunction hlg{2, 2, 5.591816f, .28466892f, .55991073f, 0, 0};
    skcms_TransferFunction pq{-107 / 128.f, 1, 32 / 2523.f, 2413 / 128.f, -2392 / 128.f, 8192 / 1305.f, 0};
    float gamma = 2.2f;
    float ootf[4] = {.2126f, .7152f, .0722f, .2f};

    explicit Scratch(uint32_t seed) {
        std::mt19937 random(seed);
        auto bytes = [&](void* at, size_t size) {
            for (size_t i = 0; i < size; ++i) static_cast<uint8_t*>(at)[i] = uint8_t(random());
        };
        auto real = [&](float lo, float hi) {
            return lo + (hi - lo) * float(random() >> 8) / float(1 << 24);
        };
        bytes(pixels, sizeof(pixels));
        bytes(image, sizeof(image));
        bytes(table, sizeof(table));
        bytes(lattice, sizeof(lattice));
        for (float& m : matrix) m = real(-2, 2);
        for (float& u : unit) u = real(0, 1);
        for (int i = 0; i < kLanes; ++i) native[i] = random() % 256;
        for (int i = 0; i < 12; ++i) stops[i] = i / 11.0f;
        for (int c = 0; c < 4; ++c) {
            for (int i = 0; i < 12; ++i) {
                // A gradient's alpha is always in [0, 1]: the lowp stages rely on it, and its end
                // stops (0, 7 of eight, 11 of twelve) are flat because t runs past them.
                const bool alpha = c == 3, end = i == 0 || i == 7 || i == 11;
                factors[c][i] = alpha ? (end ? 0 : real(-.3f, .3f)) : real(-3, 3);
                biases[c][i] = alpha ? real(.3f, .7f) : real(-1, 1);
            }
            fewStops.factors[c] = manyStops.factors[c] = factors[c];
            fewStops.biases[c] = manyStops.biases[c] = biases[c];
        }
        const float cubic[16] = {1 / 18.f, -.5f, 5 / 6.f, -7 / 18.f, 16 / 18.f, 0, -2, 7 / 6.f,
                                 1 / 18.f, .5f, 1.5f, -7 / 6.f, 0, 0, -1 / 3.f, 7 / 18.f};
        std::copy_n(cubic, 16, gather.weights);
        std::copy_n(cubic, 16, sampler.weights);
        mipmap.scaleX = mipmap.scaleY = .5f;
        mipmap.lowerWeight = .37f;
        perspectiveMipmap = mipmap;
        perspectiveMipmap.perPixel = true;
        const float inverseMatrix[9] = {1.3f, .2f, 5, -.1f, .8f, 3, .01f, -.09f, .2f};
        std::copy_n(inverseMatrix, 9, perspectiveMipmap.inv);
        noise.noiseType = SkPerlinNoiseShaderType::kFractalNoise;
        noise.baseFrequencyX = .037f;
        noise.baseFrequencyY = .051f;
        noise.stitchDataInX = 37;
        noise.stitchDataInY = 51;
        noise.numOctaves = 3;
        noise.latticeSelector = table[0];
        noise.noiseData = &lattice[0][0][0];
        stitchedNoise = noise;
        stitchedNoise.noiseType = SkPerlinNoiseShaderType::kTurbulence;
        stitchedNoise.stitching = true;
    }
};

using Context = std::function<void*(Scratch&, int x)>;
struct Step { Op op; Context context; };

enum class Values { kAny, kUnit, kCoordinate, kOneRow };
// What lowp's r,g,b,a hold before and after the steps: colours, or the floats x and y.
enum class Registers { kColors, kCoordinatesToColors, kCoordinates };
struct Case {
    std::string name;
    std::vector<Step> steps;
    Values values = Values::kAny;
    Registers registers = Registers::kColors;
};

template <typename T> Context at(T Scratch::*member) {
    return [member](Scratch& s, int) -> void* { return &(s.*member); };
}
const Context kNone = [](Scratch&, int) -> void* { return nullptr; };

float special(uint32_t i) {
    constexpr float kInf = std::numeric_limits<float>::infinity();
    static const float values[] = {
        0.f, -0.f, 1e-45f, -1e-45f, 1e-40f, -1e-39f, 1.17549435e-38f, -1.17549435e-38f, 6e-8f,
        5.9e-5f, 6.1e-5f, .0031308f, .04045f, .5f, -.5f, .99999994f, 1.f, -1.f, 1.0000001f, 1.5f,
        2.5f, -2.5f, 255.f, 65504.f, 65520.f, 8388607.5f, -8388607.5f, 16777216.f, 2147483520.f,
        -2147483520.f, 2147483648.f, -2147483648.f, -2147483904.f, 4294967296.f, -4294967296.f,
        1e20f, -1e20f, 3.4028235e38f, -3.4028235e38f, kInf, -kInf,
        std::numeric_limits<float>::quiet_NaN(),
    };
    return values[i % std::size(values)];
}

float pick(std::mt19937& random, Values values, int round) {
    const uint32_t bits = random(), kind = random() % 8;
    const float unit = float(bits >> 8) / float(1 << 24);
    switch (values) {
        case Values::kUnit:
            return kind == 0 ? 0.f : kind == 1 ? 1.f : kind == 2 ? 1e-41f : unit;
        case Values::kCoordinate:
        case Values::kOneRow:
            return kind == 0 ? std::floor(unit * 200) - 100 : kind == 1 ? std::floor(unit * 200) + .5f
                             : kind == 2 ? unit * 8192 - 4096 : unit * 24 - 4;
        case Values::kAny:
            if (kind < 3) return special(bits);
            if (kind == 3) return sk_bit_cast<float>(bits & 0xff7fffff);  // any finite number
            return round % 2 ? unit : unit * 512 - 256;
    }
    return 0;
}

bool same_float(uint32_t a, uint32_t b) {
    // x86 keeps either operand's payload when both are NaN, so any NaN equals any other.
    return a == b || (std::isnan(sk_bit_cast<float>(a)) && std::isnan(sk_bit_cast<float>(b)));
}

int gFailures = 0;
void report(const std::string& name, const char* what, int round, int index, uint32_t a, uint32_t b) {
    std::printf("DIFFER %s: %s %d in round %d: sse2 %08x (%g) avx2 %08x (%g)\n", name.c_str(), what,
                index, round, a, sk_bit_cast<float>(a), b, sk_bit_cast<float>(b));
    ++gFailures;
}

// Colour and coordinate stages: registers in, registers and memory out.
bool compare(const Machine& sse2, const Machine& avx2, bool low, const Case& test) {
    const bool coordinatesOut = test.registers == Registers::kCoordinates;
    std::mt19937 random(1);
    for (int round = 0; round < kRounds; ++round) {
        float in[8][kLanes];
        for (auto& channel : in) {
            for (float& value : channel) value = pick(random, test.values, round);
        }
        if (test.values == Values::kOneRow) std::fill_n(in[1], kLanes, in[1][0]);
        uint16_t inLow[8][kLanes];
        for (auto& channel : inLow) {
            for (uint16_t& value : channel) value = random() % 256;
        }

        uint32_t out[2][8][kLanes];
        uint8_t memory[2][sizeof(Scratch::pixels)];
        for (int which = 0; which < 2; ++which) {
            const Machine& m = which ? avx2 : sse2;
            const auto& ops = low ? m.lowp : m.highp;
            const int lanes = low ? m.lowpLanes : m.highpLanes;
            auto scratch = std::make_unique<Scratch>(round);
            for (int x = 0; x < kLanes; x += lanes) {
                // load_src and load_dst read four vectors each; a lowp coordinate fills two of them.
                alignas(64) uint8_t registers[2][4 * kLanes * sizeof(float)];
                const size_t vector = lanes * (low ? sizeof(uint16_t) : sizeof(float));
                for (int c = 0; c < 8; ++c) {
                    const void* from = low ? static_cast<const void*>(&inLow[c][x]) : &in[c][x];
                    std::memcpy(registers[c / 4] + (c % 4) * vector, from, vector);
                }
                if (test.registers != Registers::kColors) {
                    std::memcpy(registers[0], &in[0][x], 2 * vector);
                    std::memcpy(registers[0] + 2 * vector, &in[1][x], 2 * vector);
                }
                std::vector<SkRasterPipelineStage> program = {
                    {ops[int(Op::load_src)], registers[0]}, {ops[int(Op::load_dst)], registers[1]}};
                for (const Step& step : test.steps) {
                    program.push_back({ops[int(step.op)], step.context(*scratch, x)});
                }
                program.push_back({ops[int(Op::store_src)], registers[0]});
                program.push_back({ops[int(Op::store_dst)], registers[1]});
                m.run(low, x, program);
                for (int c = 0; c < 8; ++c) {
                    for (int lane = 0; lane < lanes; ++lane) {
                        uint32_t value = 0;
                        std::memcpy(&value, registers[c / 4] + (c % 4) * vector + lane * vector / lanes,
                                    vector / lanes);
                        out[which][c][x + lane] = value;
                    }
                }
                if (coordinatesOut) {
                    // x fills the first two vectors and y the next two.
                    for (int c = 0; c < 2; ++c) {
                        for (int lane = 0; lane < lanes; ++lane) {
                            std::memcpy(&out[which][2 * c][x + lane],
                                        registers[0] + 2 * c * vector + lane * sizeof(float), 4);
                            out[which][2 * c + 1][x + lane] = 0;
                        }
                    }
                }
            }
            std::memcpy(memory[which], scratch->pixels, sizeof(scratch->pixels));
        }
        for (int c = 0; c < 8; ++c) {
            for (int lane = 0; lane < kLanes; ++lane) {
                const uint32_t a = out[0][c][lane], b = out[1][c][lane];
                if (low && !coordinatesOut ? a != b : !same_float(a, b)) {
                    report(test.name, "register", round, c * 100 + lane, a, b);
                    return false;
                }
            }
        }
        for (size_t i = 0; i < sizeof(memory[0]); i += 4) {
            uint32_t a, b;
            std::memcpy(&a, memory[0] + i, 4);
            std::memcpy(&b, memory[1] + i, 4);
            if (a != b && !(test.steps[0].op == Op::store_f32 && same_float(a, b))) {
                report(test.name, "memory word", round, int(i / 4), a, b);
                return false;
            }
        }
    }
    return true;
}

// SkSL stages work on slots: slot k of a vector-wide lane group lies at k * lanes floats.
bool compare_slots(const Machine& sse2, const Machine& avx2, Op op) {
    const std::string name = SkRasterPipeline::GetOpName(op);
    auto ends = [&](const char* tail) { return std::string_view(name).ends_with(tail); };
    const bool ternary = name.starts_with("mix_") || name.starts_with("smoothstep_");
    std::mt19937 random(2);
    for (int round = 0; round < kRounds; ++round) {
        float in[kSlots][kLanes];
        for (auto& slot : in) {
            for (float& value : slot) value = pick(random, Values::kAny, round);
        }
        if (ternary && name.find("_int") != std::string::npos) {
            // An integer mix selects by a comparison's result, which is all ones or all zeros.
            for (int slot = 0; slot < 4; ++slot) {
                for (float& value : in[slot]) value = sk_bit_cast<float>(random() % 2 ? ~0u : 0u);
            }
        }
        const int32_t immediate = sk_bit_cast<int32_t>(pick(random, Values::kAny, round));

        uint32_t out[2][kSlots][kLanes];
        for (int which = 0; which < 2; ++which) {
            const Machine& m = which ? avx2 : sse2;
            const int lanes = m.highpLanes;
            for (int x = 0; x < kLanes; x += lanes) {
                alignas(64) float slots[kSlots * kLanes];
                for (int slot = 0; slot < kSlots; ++slot) {
                    std::memcpy(slots + slot * lanes, &in[slot][x], lanes * sizeof(float));
                }
                const SkRPOffset four = 4 * lanes * sizeof(float);
                SkSTArenaAlloc<256> alloc;
                void* context = slots;
                if (name.find("_imm_") != std::string::npos) {
                    context = SkRPCtxUtils::Pack(ConstantCtx{immediate, 0}, &alloc);
                } else if (name.starts_with("matrix_multiply_")) {
                    const uint8_t n = name.back() - '0';
                    context = SkRPCtxUtils::Pack(MatrixMultiplyCtx{0, n, 4, 4, n}, &alloc);
                } else if (ends("_n_floats") || ends("_n_ints") || ends("_n_uints")) {
                    context = ternary ? SkRPCtxUtils::Pack(TernaryOpCtx{0, four}, &alloc)
                                      : SkRPCtxUtils::Pack(BinaryOpCtx{0, four}, &alloc);
                }
                std::vector<SkRasterPipelineStage> program = {
                    {m.highp[int(Op::set_base_pointer)], slots}, {m.highp[int(op)], context}};
                m.run(false, x, program);
                for (int slot = 0; slot < kSlots; ++slot) {
                    std::memcpy(&out[which][slot][x], slots + slot * lanes, lanes * sizeof(float));
                }
            }
        }
        for (int slot = 0; slot < kSlots; ++slot) {
            for (int lane = 0; lane < kLanes; ++lane) {
                if (!same_float(out[0][slot][lane], out[1][slot][lane])) {
                    report(name, "slot", round, slot * 100 + lane, out[0][slot][lane], out[1][slot][lane]);
                    std::printf("  inputs");
                    for (int s = 0; s < 12; ++s) std::printf(" %a", in[s][lane]);
                    std::printf(" immediate %08x\n", immediate);
                    return false;
                }
            }
        }
    }
    return true;
}

// Stages that only move values, keep lane masks, jump or trace: nothing is computed.
bool only_moves(Op op, bool sksl) {
    const std::string name = SkRasterPipeline::GetOpName(op);
    static const std::set<std::string> kOps = {
        "load_src", "store_src", "load_dst", "store_dst", "store_src_a", "store_src_rg", "load_src_rg",
        "callback", "stack_checkpoint", "stack_rewind", "set_base_pointer", "init_lane_masks",
        "exchange_src", "case_op", "continue_op", "jump", "shuffle"};
    static const char* kSksl[] = {"load_", "store_condition", "store_loop", "store_return", "merge_",
                                  "mask_off_", "reenable_", "branch_", "copy_", "splat_", "swizzle_",
                                  "trace_"};
    if (kOps.count(name) || name.starts_with("debug_")) return true;
    return sksl && std::any_of(std::begin(kSksl), std::end(kSksl),
                               [&](const char* head) { return name.starts_with(head); });
}

std::vector<Case> highp_cases() {
    std::vector<Case> cases;
    auto add = [&](Op op, Context context, Values values = Values::kAny) {
        cases.push_back({SkRasterPipeline::GetOpName(op), {{op, context}}, values});
    };
    for (Op op : {Op::move_src_dst, Op::move_dst_src, Op::swap_src_dst, Op::clamp_01, Op::clamp_a_01,
                  Op::clamp_gamut, Op::premul, Op::premul_dst, Op::force_opaque, Op::force_opaque_dst,
                  Op::swap_rb, Op::swap_rb_dst, Op::black_color, Op::white_color, Op::seed_shader,
                  Op::alpha_to_gray, Op::alpha_to_gray_dst, Op::alpha_to_red, Op::alpha_to_red_dst,
                  Op::bt709_luminance_or_luma_to_alpha, Op::bt709_luminance_or_luma_to_rgb,
                  Op::srcatop, Op::dstatop, Op::srcin, Op::dstin, Op::srcout, Op::dstout, Op::srcover,
                  Op::dstover, Op::modulate, Op::multiply, Op::plus_, Op::screen, Op::xor_, Op::clear,
                  Op::darken, Op::difference, Op::exclusion, Op::hardlight, Op::lighten, Op::overlay,
                  Op::colorburn, Op::colordodge, Op::softlight, Op::hue, Op::saturation, Op::color,
                  Op::luminosity, Op::clamp_x_1, Op::mirror_x_1, Op::repeat_x_1, Op::xy_to_unit_angle,
                  Op::xy_to_radius, Op::unpremul, Op::unpremul_polar, Op::rgb_to_hsl, Op::hsl_to_rgb,
                  Op::clamp_rgb_0, Op::css_lab_to_xyz, Op::css_oklab_to_linear_srgb,
                  Op::css_oklab_gamut_map_to_linear_srgb, Op::css_hcl_to_lab, Op::css_hsl_to_srgb,
                  Op::css_hwb_to_srgb, Op::gauss_a_to_rgba, Op::negate_x,
                  Op::xy_to_2pt_conical_focal_on_circle, Op::alter_2pt_conical_unswap}) {
        add(op, kNone);
    }
    for (Op op : {Op::set_rgb, Op::unbounded_set_rgb, Op::matrix_translate, Op::matrix_scale_translate,
                  Op::matrix_2x3, Op::matrix_perspective, Op::matrix_3x3, Op::matrix_3x4,
                  Op::matrix_4x5, Op::matrix_4x3}) {
        add(op, at(&Scratch::matrix));
    }
    for (Op op : {Op::dither, Op::scale_1_float, Op::scale_1_float_unrounded,
                  Op::scale_1_float_accurate, Op::lerp_1_float}) {
        add(op, at(&Scratch::unit));
    }
    for (Op op : {Op::scale_native, Op::lerp_native}) {
        add(op, [](Scratch& s, int x) -> void* { return s.unit + x; });
    }
    for (Op op : {Op::uniform_color, Op::uniform_color_dst, Op::unbounded_uniform_color}) {
        add(op, at(&Scratch::color));
    }
    for (Op op : {Op::scale_u8, Op::scale_565, Op::lerp_u8, Op::lerp_565, Op::srcover_rgba_8888,
                  Op::store_r8,
#define FORMAT(f) Op::load_##f, Op::load_##f##_dst, Op::store_##f
                  FORMAT(a8), FORMAT(565), FORMAT(4444), FORMAT(8888), FORMAT(rg88), FORMAT(16161616),
                  FORMAT(a16), FORMAT(r16), FORMAT(rg1616), FORMAT(f16), FORMAT(af16), FORMAT(rf16),
                  FORMAT(rgf16), FORMAT(f32), FORMAT(1010102), FORMAT(1010102_xr), FORMAT(10x6),
                  FORMAT(10101010_xr)}) {
#undef FORMAT
        add(op, at(&Scratch::memory));
    }
    for (Op op : {Op::gather_a8, Op::gather_565, Op::gather_4444, Op::gather_8888, Op::gather_rg88,
                  Op::gather_16161616, Op::gather_a16, Op::gather_r16, Op::gather_rg1616,
                  Op::gather_f16, Op::gather_af16, Op::gather_rf16, Op::gather_rgf16, Op::gather_f32,
                  Op::gather_1010102, Op::gather_1010102_xr, Op::gather_10x6, Op::gather_10101010_xr,
                  Op::bilerp_clamp_8888, Op::bilerp_clamp_8888_uniform_y,
                  Op::bilerp_clamp_8888_force_highp, Op::bicubic_clamp_8888}) {
        add(op, at(&Scratch::gather));
        add(op, at(&Scratch::gather), Values::kCoordinate);
    }
    add(Op::swizzle, [](Scratch&, int) -> void* {
        void* order = nullptr;
        std::memcpy(&order, "bg1r", 4);
        return order;
    });
    add(Op::emboss, at(&Scratch::emboss));
    add(Op::byte_tables, at(&Scratch::tables));
    for (auto tf : {&Scratch::srgb, &Scratch::inverse}) add(Op::parametric, at(tf));
    add(Op::gamma_, at(&Scratch::gamma));
    add(Op::PQish, at(&Scratch::pq));
    add(Op::HLGish, at(&Scratch::hlg));
    add(Op::HLGinvish, at(&Scratch::hlg));
    add(Op::ootf, at(&Scratch::ootf));
    for (Op op : {Op::repeat_x, Op::repeat_y, Op::mirror_x, Op::mirror_y}) add(op, at(&Scratch::tile));
    add(Op::clamp_x_and_y, at(&Scratch::clamp));
    for (Op op : {Op::decal_x, Op::decal_y, Op::decal_x_and_y}) {
        cases.push_back({SkRasterPipeline::GetOpName(op),
                         {{op, at(&Scratch::decal)}, {Op::check_decal_mask, at(&Scratch::decal)}}});
    }
    // An evenly spaced lookup indexes by t without a clamp, so t stays in [0, 1].
    for (auto stops : {&Scratch::fewStops, &Scratch::manyStops}) {
        add(Op::evenly_spaced_gradient, at(stops), Values::kUnit);
        add(Op::gradient, at(stops));
    }
    add(Op::evenly_spaced_2_stop_gradient, at(&Scratch::twoStops));
    for (Op op : {Op::xy_to_2pt_conical_strip, Op::xy_to_2pt_conical_well_behaved,
                  Op::xy_to_2pt_conical_smaller, Op::xy_to_2pt_conical_greater,
                  Op::alter_2pt_conical_compensate_focal}) {
        add(op, at(&Scratch::conical));
    }
    for (Op op : {Op::mask_2pt_conical_nan, Op::mask_2pt_conical_degenerates}) {
        cases.push_back({SkRasterPipeline::GetOpName(op),
                         {{op, at(&Scratch::conical)},
                          {Op::apply_vector_mask,
                           [](Scratch& s, int) -> void* { return s.conical.fMask; }}}});
    }
    for (auto [setup, x, y] : std::vector<std::array<Op, 3>>{
                 {Op::bilinear_setup, Op::bilinear_nx, Op::bilinear_py},
                 {Op::bilinear_setup, Op::bilinear_px, Op::bilinear_ny},
                 {Op::bicubic_setup, Op::bicubic_n3x, Op::bicubic_p1y},
                 {Op::bicubic_setup, Op::bicubic_n1x, Op::bicubic_p3y},
                 {Op::bicubic_setup, Op::bicubic_p1x, Op::bicubic_n3y},
                 {Op::bicubic_setup, Op::bicubic_p3x, Op::bicubic_n1y}}) {
        Case test{SkRasterPipeline::GetOpName(x), {}};
        for (Op op : {setup, x, y, Op::accumulate}) test.steps.push_back({op, at(&Scratch::sampler)});
        cases.push_back(test);
    }
    for (auto mip : {&Scratch::mipmap, &Scratch::perspectiveMipmap}) {
        Case test{"mipmap_linear", {}};
        for (Op op : {Op::mipmap_linear_init, Op::mipmap_linear_update, Op::mipmap_linear_finish}) {
            test.steps.push_back({op, at(mip)});
        }
        cases.push_back(test);
    }
    add(Op::perlin_noise, at(&Scratch::noise));
    add(Op::perlin_noise, at(&Scratch::stitchedNoise), Values::kCoordinate);
    return cases;
}

std::vector<Case> lowp_cases() {
    std::vector<Case> cases;
    constexpr Registers kIn = Registers::kCoordinatesToColors, kInOut = Registers::kCoordinates;
    auto add = [&](Op op, Context context, Registers registers = Registers::kColors,
                   Values values = Values::kAny) {
        cases.push_back({std::string("lowp ") + SkRasterPipeline::GetOpName(op), {{op, context}}, values,
                         registers});
    };
    for (Op op : {Op::move_src_dst, Op::move_dst_src, Op::swap_src_dst, Op::clamp_01, Op::clamp_a_01,
                  Op::clamp_gamut, Op::premul, Op::premul_dst, Op::force_opaque, Op::force_opaque_dst,
                  Op::swap_rb, Op::swap_rb_dst, Op::black_color, Op::white_color, Op::alpha_to_gray,
                  Op::alpha_to_gray_dst, Op::alpha_to_red, Op::alpha_to_red_dst,
                  Op::bt709_luminance_or_luma_to_alpha, Op::bt709_luminance_or_luma_to_rgb,
                  Op::srcatop, Op::dstatop, Op::srcin, Op::dstin, Op::srcout, Op::dstout, Op::srcover,
                  Op::dstover, Op::modulate, Op::multiply, Op::plus_, Op::screen, Op::xor_, Op::clear,
                  Op::darken, Op::difference, Op::exclusion, Op::hardlight, Op::lighten,
                  Op::overlay}) {
        add(op, kNone);
    }
    for (Op op : {Op::seed_shader, Op::clamp_x_1, Op::mirror_x_1, Op::repeat_x_1, Op::xy_to_unit_angle,
                  Op::xy_to_radius}) {
        add(op, kNone, kInOut);
    }
    for (Op op : {Op::matrix_translate, Op::matrix_scale_translate, Op::matrix_2x3,
                  Op::matrix_perspective}) {
        add(op, at(&Scratch::matrix), kInOut);
    }
    add(Op::clamp_x_and_y, at(&Scratch::clamp), kInOut);
    for (Op op : {Op::decal_x, Op::decal_y, Op::decal_x_and_y}) {
        cases.push_back({std::string("lowp ") + SkRasterPipeline::GetOpName(op),
                         {{op, at(&Scratch::decal)}, {Op::load_8888, at(&Scratch::memory)},
                          {Op::check_decal_mask, at(&Scratch::decal)}},
                         Values::kAny, kIn});
    }
    for (Op op : {Op::set_rgb, Op::scale_1_float, Op::scale_1_float_accurate, Op::lerp_1_float}) {
        add(op, at(&Scratch::unit));
    }
    for (Op op : {Op::scale_native, Op::lerp_native}) {
        add(op, [](Scratch& s, int x) -> void* { return s.native + x; });
    }
    for (Op op : {Op::uniform_color, Op::uniform_color_dst}) add(op, at(&Scratch::color));
    for (Op op : {Op::scale_u8, Op::scale_565, Op::lerp_u8, Op::lerp_565, Op::srcover_rgba_8888,
                  Op::store_r8, Op::load_a8, Op::load_a8_dst, Op::store_a8, Op::load_565,
                  Op::load_565_dst, Op::store_565, Op::load_4444, Op::load_4444_dst, Op::store_4444,
                  Op::load_8888, Op::load_8888_dst, Op::store_8888, Op::load_rg88, Op::load_rg88_dst,
                  Op::store_rg88}) {
        add(op, at(&Scratch::memory));
    }
    add(Op::emboss, at(&Scratch::emboss));
    add(Op::swizzle, [](Scratch&, int) -> void* {
        void* order = nullptr;
        std::memcpy(&order, "bg1r", 4);
        return order;
    });
    for (Op op : {Op::gather_a8, Op::gather_565, Op::gather_4444, Op::gather_8888, Op::gather_rg88,
                  Op::bilerp_clamp_8888}) {
        add(op, at(&Scratch::gather), kIn);
        add(op, at(&Scratch::gather), kIn, Values::kCoordinate);
    }
    add(Op::bilerp_clamp_8888_uniform_y, at(&Scratch::gather), kIn, Values::kOneRow);
    for (auto stops : {&Scratch::fewStops, &Scratch::manyStops}) {
        add(Op::evenly_spaced_gradient, at(stops), kIn, Values::kUnit);
        add(Op::gradient, at(stops), kIn);
    }
    add(Op::evenly_spaced_2_stop_gradient, at(&Scratch::twoStops), kIn);
    return cases;
}

// Every stage of a table is compared here or only moves values.
void check_covered(const char* table, const std::vector<Op>& all, const std::set<Op>& compared,
                   const std::set<Op>& sksl) {
    for (Op op : all) {
        if (!compared.count(op) && !only_moves(op, sksl.count(op) != 0)) {
            std::printf("NOT COMPARED %s %s\n", table, SkRasterPipeline::GetOpName(op));
            ++gFailures;
        }
    }
}
}  // namespace

int main() {
    const Machine sse2;
    SkCpu::CacheRuntimeFeatures();
    if (!SkCpu::Supports(SkX64::ML3)) {
        std::puts("SKIPPED: this CPU has no AVX2");
        return 77;
    }
    SkOpts::Init_ml3();
    const Machine avx2;
    if (sse2.highpLanes != 4 || avx2.highpLanes != 8) {
        std::printf("WRONG BUILDS: %d and %d lanes\n", sse2.highpLanes, avx2.highpLanes);
        return 1;
    }
    // Whatever this CPU offers, Skia must end up on the AVX2 stages.
    SkGraphics::Init();
    if (Machine().highp != avx2.highp || Machine().lowp != avx2.lowp) {
        std::puts("DIFFER: SkGraphics::Init installed stages other than AVX2's");
        ++gFailures;
    }

#define M(op) Op::op,
    const std::vector<Op> all = {SK_RASTER_PIPELINE_OPS_ALL(M)}, low = {SK_RASTER_PIPELINE_OPS_LOWP(M)};
    const std::set<Op> sksl = {SK_RASTER_PIPELINE_OPS_SKSL(M)};
#undef M
    std::set<Op> compared, comparedLow;
    for (const Case& test : highp_cases()) {
        compare(sse2, avx2, false, test);
        for (const Step& step : test.steps) compared.insert(step.op);
    }
    for (const Case& test : lowp_cases()) {
        compare(sse2, avx2, true, test);
        for (const Step& step : test.steps) comparedLow.insert(step.op);
    }
    for (Op op : sksl) {
        if (!only_moves(op, true)) {
            compare_slots(sse2, avx2, op);
            compared.insert(op);
        }
    }
    check_covered("highp", all, compared, sksl);
    check_covered("lowp", low, comparedLow, {});
    std::printf("%zu highp and %zu lowp stages compared, %d failures\n", compared.size(),
                comparedLow.size(), gFailures);
    return gFailures ? 1 : 0;
}
