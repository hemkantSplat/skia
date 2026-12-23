/* Evaluate the compiled mesh stages with runtime effects; SkDraw owns triangle coverage and clipping. */
#include "src/core/SkMeshRasterPriv.h"
#include "src/core/SkMeshPriv.h"
#include "src/core/SkRuntimeEffectPriv.h"
#include "src/core/SkBitmapDevice.h"
#include "src/core/SkVertState.h"
#include "src/core/SkAutoBlitterChoose.h"
#include "src/core/SkDraw.h"
#include "src/core/SkRasterClip.h"
#include "src/core/SkRasterPool.h"
#include "src/core/SkScan.h"
#include "include/core/SkBitmap.h"
#include "include/core/SkData.h"
#include "src/effects/colorfilters/SkColorSpaceXformColorFilter.h"
#include "src/sksl/ir/SkSLProgram.h"
#include "include/core/SkBlender.h"
#include "include/core/SkCanvas.h"
#include "include/core/SkColorSpace.h"
#include "include/core/SkPaint.h"
#include "include/core/SkPixmap.h"
#include "include/core/SkShader.h"
#include "include/core/SkMatrix.h"
#include "include/core/SkSurface.h"
#include "include/core/SkVertices.h"
#include "include/private/SkTo.h"
#include <algorithm>
#include <cstring>
#include <vector>

namespace {
int components(SkMeshSpecification::Varying::Type type) { return (static_cast<int>(type) % 4) + 1; }
std::string stage_source(const SkSL::Program& program, const std::string& prefix) {
    std::string source = program.description();
    size_t pos = 0;
    while ((pos = source.find(" main(", pos)) != std::string::npos) {
        source.replace(pos + 1, 4, prefix + "stage");
        pos += prefix.size() + 7;
    }
    const std::string color_layout = "layout (color) ";
    while ((pos = source.find(color_layout)) != std::string::npos) source.erase(pos, color_layout.size());
    return source;
}
void bind_mesh(SkRuntimeShaderBuilder& builder, const SkMesh& mesh) {
    auto uniforms = SkRuntimeEffectPriv::TransformUniforms(
        mesh.spec()->uniforms(), mesh.refUniforms(), mesh.spec()->colorSpace());
    for (const auto& u : builder.effect()->uniforms()) {
        if (const auto* source = mesh.spec()->findUniform(u.name)) {
            builder.uniform(u.name).set(uniforms->bytes() + source->offset,
                                       static_cast<int>(source->sizeInBytes()));
        }
    }
    for (const auto& c : builder.effect()->children()) {
        if (const auto* source = mesh.spec()->findChild(c.name)) {
            const auto& child = mesh.children()[source->index];
            switch (source->type) {
                case SkRuntimeEffect::ChildType::kShader: builder.child(c.name) = sk_ref_sp(child.shader()); break;
                case SkRuntimeEffect::ChildType::kColorFilter: builder.child(c.name) = sk_ref_sp(child.colorFilter()); break;
                case SkRuntimeEffect::ChildType::kBlender: builder.child(c.name) = sk_ref_sp(child.blender()); break;
            }
        }
    }
}
}

const SkMeshRasterProgram& SkMeshRasterPriv::Get(const SkMeshSpecification& spec) {
    spec.fRasterOnce([&] { spec.fRasterProgram = Make(spec); });
    return *spec.fRasterProgram;
}

std::unique_ptr<const SkMeshRasterProgram> SkMeshRasterPriv::Make(const SkMeshSpecification& spec) {
    auto result = std::make_unique<SkMeshRasterProgram>();
    const auto& vs = *SkMeshSpecificationPriv::VS(spec);
    const auto& fs = *SkMeshSpecificationPriv::FS(spec);
    const std::string originals = vs.description() + fs.description();
    for (int suffix = 0;; ++suffix) {
        result->prefix = "cfMesh" + std::to_string(suffix) + "_";
        if (originals.find(result->prefix) == std::string::npos) break;
    }
    const auto& p = result->prefix;
    const auto varyings = SkMeshSpecificationPriv::Varyings(spec);
    for (const auto& v : varyings) result->slots += components(v.type);
    const int groups = (result->slots + 3) / 4;
    std::string source = stage_source(vs, p);
    source += "uniform float4 " + p + "attrs[" + std::to_string(spec.attributes().size()) + "];\n";
    source += "float4 main(float2 xy) { Attributes a;\n";
    size_t attribute = 0;
    for (const auto& a : spec.attributes()) {
        const int count = static_cast<int>(a.type) == 4 ? 4 : static_cast<int>(a.type) + 1;
        source += "a." + std::string(a.name.c_str()) + "=" + p + "attrs[" + std::to_string(attribute++) + "].";
        source += std::string("xyzw", count) + ";\n";
    }
    source += "Varyings v=" + p + "stage(a); float " + p + "slots[" + std::to_string(groups * 4) + "];\n";
    int slot = 0;
    for (const auto& v : varyings) {
        for (int c = 0; c < components(v.type); ++c) {
            source += p + "slots[" + std::to_string(slot++) + "]=float(v." + v.name.c_str();
            if (components(v.type) > 1) source += std::string(".") + "xyzw"[c];
            source += ");\n";
        }
    }
    while (slot < groups * 4) source += p + "slots[" + std::to_string(slot++) + "]=0;\n";
    for (int group = 0; group < groups; ++group) {
        source += "if (xy.x<" + std::to_string(group + 1) + ") return float4(";
        for (int c = 0; c < 4; ++c) {
            if (c) source += ",";
            source += p + "slots[" + std::to_string(group * 4 + c) + "]";
        }
        source += ");\n";
    }
    source += "return float4(0); }";
    auto vertex = SkRuntimeEffect::MakeForShader(SkString(source));
    result->vertex = vertex.effect;
    if (!vertex.effect) { result->error = "raster mesh VS: " + std::string(vertex.errorText.c_str()); return result; }

    source = stage_source(fs, p);
    source += "uniform float3x3 " + p + "bary; uniform float4 " + p + "values[" + std::to_string(groups * 3) + "];\n";
    source += "uniform shader " + p + "paint;\n";
    const bool colors = SkMeshSpecificationPriv::HasColors(spec);
    if (colors) source += "uniform blender " + p + "blend; uniform colorFilter " + p + "xform;\n";
    source += "float4 main(float2 xy) { float3 b=" + p + "bary*float3(xy,1); b.z=1-b.x-b.y; Varyings v;\n";
    slot = 0;
    const char* types[] = {"float", "float2", "float3", "float4", "half", "half2", "half3", "half4"};
    for (const auto& v : varyings) {
        source += "v." + std::string(v.name.c_str()) + "=" + types[static_cast<int>(v.type)] + "(";
        for (int c = 0; c < components(v.type); ++c, ++slot) {
            if (c) source += ",";
            source += "(";
            for (int vertex_index = 0; vertex_index < 3; ++vertex_index) {
                if (vertex_index) source += "+";
                source += p + "values[" + std::to_string(vertex_index * groups + slot / 4) + "].";
                source += "xyzw"[slot % 4];
                source += std::string("*b.") + "xyz"[vertex_index];
            }
            source += ")";
        }
        source += ");\n";
    }
    if (colors) {
        const bool half = SkMeshSpecificationPriv::GetColorType(spec) == SkMeshSpecificationPriv::ColorType::kHalf4;
        source += std::string(half ? "half4" : "float4") + " color; float2 local=" + p + "stage(v,color);\n";
        if (SkMeshSpecificationPriv::AlphaType(spec) == kOpaque_SkAlphaType) source += "color.a=1;\n";
        if (SkMeshSpecificationPriv::AlphaType(spec) == kUnpremul_SkAlphaType) source += "color.rgb*=color.a;\n";
        source += "return " + p + "blend.eval(" + p + "paint.eval(local)," + p + "xform.eval(half4(color))); }";
    } else {
        source += "return " + p + "paint.eval(" + p + "stage(v)); }";
    }
    auto fragment = SkRuntimeEffect::MakeForShader(SkString(source));
    result->fragment = fragment.effect;
    if (!fragment.effect) result->error = "raster mesh FS: " + std::string(fragment.errorText.c_str());
    return result;
}

void SkMeshRasterPriv::Draw(SkBitmapDevice* device, const SkMesh& mesh,
                            sk_sp<SkBlender> blender, const SkPaint& paint) {
    const auto& program = Get(*mesh.spec());
    if (!program.error.empty()) return;
    const int groups = (program.slots + 3) / 4;
    const auto& p = program.prefix;
    SkRuntimeShaderBuilder vertex(program.vertex), fragment(program.fragment);
    bind_mesh(vertex, mesh);
    bind_mesh(fragment, mesh);
    auto destination = device->imageInfo().refColorSpace();
    if (!destination) destination = SkColorSpace::MakeSRGB();
    auto working = sk_ref_sp(mesh.spec()->colorSpace());
    if (!working) working = destination;
    auto paintShader = paint.refShader() ? paint.refShader() :
        SkShaders::Color(paint.getColor4f().makeOpaque(), nullptr);
    // Mesh stages use the specification space; paint enters primitive blending in destination space.
    fragment.child(p + "paint") = paintShader->makeWithWorkingColorSpace(destination, working);
    if (SkMeshSpecificationPriv::HasColors(*mesh.spec())) {
        fragment.child(p + "blend") = blender ? std::move(blender) : SkBlender::Mode(SkBlendMode::kModulate);
        sk_sp<SkColorFilter> xform = sk_make_sp<SkColorSpaceXformColorFilter>(
            sk_ref_sp(mesh.spec()->colorSpace()), destination);
        fragment.child(p + "xform") = std::move(xform);
    }
    const size_t count = mesh.vertexCount();
    const auto* vertices = static_cast<const uint8_t*>(
        static_cast<const SkMeshPriv::VB*>(mesh.vertexBuffer())->peek()) + mesh.vertexOffset();
    const auto* instances = mesh.instanceBuffer() ? static_cast<const uint8_t*>(
        static_cast<const SkMeshPriv::VB*>(mesh.instanceBuffer())->peek()) + mesh.instanceOffset() : nullptr;
    const uint16_t* indices = mesh.indexBuffer() ? reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(
        static_cast<const SkMeshPriv::IB*>(mesh.indexBuffer())->peek()) + mesh.indexOffset()) : nullptr;
    const size_t instanceCount = instances ? mesh.instanceCount() : 1;
    size_t position_slot = 0;
    for (const auto& v : SkMeshSpecificationPriv::Varyings(*mesh.spec())) {
        if (v.name.equals("position")) break;
        position_slot += components(v.type);
    }

    const SkRuntimeEffect::Uniform* attrsU = program.vertex->findUniform(p + "attrs");
    const SkRuntimeEffect::Uniform* baryU = program.fragment->findUniform(p + "bary");
    const SkRuntimeEffect::Uniform* valuesU = program.fragment->findUniform(p + "values");
    if (!attrsU || !baryU || !valuesU) return;
    const size_t attrsOffset = attrsU->offset;
    const size_t baryOffset = baryU->offset;
    const size_t valuesOffset = valuesU->offset;
    const size_t attrsFloats = mesh.spec()->attributes().size() * 4;
    const auto specAttrs = mesh.spec()->attributes();
    const size_t vStride = mesh.spec()->stride();
    const size_t iStride = mesh.spec()->instanceStride();
    const SkImageInfo evalInfo = SkImageInfo::Make(groups, 1, kRGBA_F32_SkColorType,
        kPremul_SkAlphaType, sk_ref_sp(mesh.spec()->colorSpace()));
    const SkIRect evaluationRect = SkIRect::MakeWH(groups, 1);
    const SkRasterClip evaluationClip(evaluationRect);
    const void* baseVUniforms = vertex.uniforms()->data();
    const size_t vUniformSize = vertex.uniforms()->size();
    const auto vChildren = vertex.children();

    // Vertex stages read no destination pixels, so every vertex evaluates before any triangle draws.
    std::vector<float> values(instanceCount * count * groups * 4);
    std::vector<SkPoint> positions(instanceCount * count);

    // One thread's evaluation of the vertex stage: a row of `groups` pixels per vertex.
    struct Evaluation {
        SkBitmap pixels;
        sk_sp<SkData> uniforms;
        float* attributes = nullptr;
        skcpu::Draw draw;
        SkAutoBlitterChoose blitter;
    };
    auto prepare = [&](Evaluation& e) {
        if (!e.pixels.tryAllocPixels(evalInfo)) return false;
        e.uniforms = SkData::MakeWithCopy(baseVUniforms, vUniformSize);
        e.attributes = reinterpret_cast<float*>(
            static_cast<uint8_t*>(e.uniforms->writable_data()) + attrsOffset);
        SkPaint paint;
        paint.setBlendMode(SkBlendMode::kSrc);
        paint.setShader(program.vertex->makeShader(e.uniforms, vChildren));
        e.draw.fDst = e.pixels.pixmap();
        e.draw.fCTM = &SkMatrix::I();
        e.draw.fRC = &evaluationClip;
        return e.blitter.choose(e.draw, nullptr, paint, SkRect::Make(evaluationRect)) != nullptr;
    };
    auto evaluate = [&](Evaluation& e, size_t instance) {
        for (size_t v = 0; v < count; ++v) {
            std::memset(e.attributes, 0, attrsFloats * sizeof(float));
            size_t a_index = 0;
            for (const auto& a : specAttrs) {
                const auto* data = a.rate == SkMeshSpecification::Attribute::Rate::kInstance ?
                    instances + instance * iStride : vertices + v * vStride;
                float* out = e.attributes + a_index++ * 4;
                if (a.type == SkMeshSpecification::Attribute::Type::kUByte4_unorm) {
                    for (int c = 0; c < 4; ++c) out[c] = data[a.offset + c] * (1.f / 255.f);
                } else { std::memcpy(out, data + a.offset, SkMeshSpecificationPriv::AttrTypeByteSize(a.type)); }
            }
            SkScan::FillIRect(evaluationRect, evaluationClip, e.blitter.get());
            const size_t at = instance * count + v;
            float* output = values.data() + at * groups * 4;
            std::memcpy(output, e.pixels.pixmap().addr(), groups * 4 * sizeof(float));
            positions[at] = {output[position_slot], output[position_slot + 1]};
        }
    };
    constexpr size_t kBatch = 64;
    // Evaluating an instance costs half what a triangle does.
    const int batches = instanceCount < 2 * SK_RASTER_PARALLEL_MIN_TRIANGLES
                                ? 1 : SkToInt((instanceCount + kBatch - 1) / kBatch);
    if (!skcpu::RasterParallel<Evaluation>(batches, prepare, [&](Evaluation& e, int batch) {
            const size_t end = batches == 1 ? instanceCount : std::min(instanceCount, (batch + 1) * kBatch);
            for (size_t instance = batch * kBatch; instance < end; ++instance) evaluate(e, instance);
        })) {
        return;
    }

    // Collect triangles and precompute each triangle's column-major 3x3 barycentric matrix once.
    std::vector<SkPoint> triangles;
    std::vector<uint32_t> triangleIds;
    std::vector<float> bary9s;
    {
        VertState probe(count, indices, mesh.indexCount());
        auto probeProc = probe.chooseProc(mesh.mode() == SkMesh::Mode::kTriangles ?
            SkVertices::kTriangles_VertexMode : SkVertices::kTriangleStrip_VertexMode);
        size_t trisPerInst = 0;
        while (probeProc(&probe)) ++trisPerInst;
        triangles.reserve(instanceCount * trisPerInst * 3);
        triangleIds.reserve(instanceCount * trisPerInst * 3);
        bary9s.reserve(instanceCount * trisPerInst * 9);
    }
    const SkPoint weights[] = {{1, 0}, {0, 1}, {0, 0}};
    for (size_t instance = 0; instance < instanceCount; ++instance) {
        VertState state(count, indices, mesh.indexCount());
        auto proc = state.chooseProc(mesh.mode() == SkMesh::Mode::kTriangles ?
            SkVertices::kTriangles_VertexMode : SkVertices::kTriangleStrip_VertexMode);
        while (proc(&state)) {
            const uint32_t i0 = static_cast<uint32_t>(instance * count + static_cast<size_t>(state.f0));
            const uint32_t i1 = static_cast<uint32_t>(instance * count + static_cast<size_t>(state.f1));
            const uint32_t i2 = static_cast<uint32_t>(instance * count + static_cast<size_t>(state.f2));
            const SkPoint tri[3] = {positions[i0], positions[i1], positions[i2]};
            SkMatrix bary;
            if (!bary.setPolyToPoly(SkSpan(tri, 3), weights)) continue;
            triangles.push_back(tri[0]);
            triangles.push_back(tri[1]);
            triangles.push_back(tri[2]);
            triangleIds.push_back(i0);
            triangleIds.push_back(i1);
            triangleIds.push_back(i2);
            bary9s.push_back(bary.get(0)); bary9s.push_back(bary.get(3)); bary9s.push_back(bary.get(6));
            bary9s.push_back(bary.get(1)); bary9s.push_back(bary.get(4)); bary9s.push_back(bary.get(7));
            bary9s.push_back(bary.get(2)); bary9s.push_back(bary.get(5)); bary9s.push_back(bary.get(8));
        }
    }
    if (triangles.empty()) return;

    // As SkBitmapDevice::BDDraw: the device's pixels, matrix and clip.
    skcpu::Draw draw;
    if (!device->accessPixels(&draw.fDst)) draw.fDst.reset(device->imageInfo(), nullptr, 0);
    draw.fCTM = &device->localToDevice();
    draw.fRC = &device->fRCStack.rc();
    const auto fChildren = fragment.children();
    const size_t groupBytes = static_cast<size_t>(groups) * 4 * sizeof(float);
    const size_t groupFloats = static_cast<size_t>(groups) * 4;
    draw.drawTriangles(
        triangles,
        *fragment.uniforms(),
        [&](sk_sp<SkData> localUniforms) {
            SkPaint shaded = paint;
            shaded.setShader(program.fragment->makeShader(std::move(localUniforms), fChildren)
                ->makeWithWorkingColorSpace(working, destination));
            return shaded;
        },
        [&](int t, void* uniformBytes) {
            auto* dst = static_cast<uint8_t*>(uniformBytes);
            std::memcpy(dst + baryOffset, bary9s.data() + static_cast<size_t>(t) * 9, 9 * sizeof(float));
            uint8_t* vDst = dst + valuesOffset;
            for (int v = 0; v < 3; ++v) {
                std::memcpy(vDst + static_cast<size_t>(v) * groupBytes,
                            values.data() + static_cast<size_t>(triangleIds[static_cast<size_t>(t) * 3 + v]) * groupFloats,
                            groupBytes);
            }
        });
}
