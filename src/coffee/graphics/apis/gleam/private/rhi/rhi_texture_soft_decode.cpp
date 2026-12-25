#include "task.h"
#include <coffee/graphics/apis/gleam/rhi_texture.h>
#include <peripherals/constants.h>
#include <peripherals/libc/types.h>
#include <peripherals/typing/enum/pixels/format.h>
#include <peripherals/typing/enum/pixels/format_transform.h>

#include <algorithm>
#include <array>
#include <functional>
#include <peripherals/stl/range.h>

#if defined(GLEAM_ENABLE_SOFTWARE_BCN)
#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#include <bcdec.h>
#endif

#if defined(GLEAM_ENABLE_SOFTWARE_PVRTC)
#include <pvrtcdec/PVRTDecompress.h>
#endif

#define NOT_SUPPORTED " not supported by hardware and no software fallback"

#include <coffee/core/debug/formatting.h>

namespace gleam {

struct texture_decode_not_available : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct texture_decode_not_implemented : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

using typing::pixels::pix_fmt;

#if defined(GLEAM_ENABLE_SOFTWARE_BCN) || defined(GLEAM_ENABLE_SOFTWARE_PVRTC)
static semantic::Span<const char> aligned_blocks(
    semantic::Span<const char> data, std::vector<u64>& storage)
{
    if(reinterpret_cast<uintptr_t>(data.data()) % alignof(u64) == 0)
        return data;
    storage.resize((data.size_bytes() + sizeof(u64) - 1) / sizeof(u64));
    std::memcpy(storage.data(), data.data(), data.size_bytes());
    return semantic::Span<const char>(
        reinterpret_cast<const char*>(storage.data()), data.size_bytes());
}
#endif

bool texture_t::requires_software_decode() const
{
    using Comp = typing::pixels::comp_flags;

    if(m_format.pixfmt == pix_fmt::BCn)
    {
        const auto s3tc_support = m_features.tex.ext.s3tc;
        const auto rgtc_support = m_features.tex.gl.rgtc ||
                                  m_features.tex.arb.rgtc ||
                                  m_features.tex.ext.rgtc;
        const auto bptc_support = m_features.tex.gl.bptc ||
                                  m_features.tex.arb.bptc ||
                                  m_features.tex.ext.bptc;
#if defined(GLEAM_ENABLE_SOFTWARE_BCN)
        /* A swizzle the context cannot do is applied by decoding; it has to
         * be set before alloc() */
        if(m_emulate_swizzle &&
           stl_types::any_of(
               m_format.cmpflg, Comp::BC1, Comp::BC2, Comp::BC3, Comp::BC4, Comp::BC5))
            return true;
        if(stl_types::any_of(
               m_format.cmpflg, Comp::BC1, Comp::BC2, Comp::BC3) &&
           !s3tc_support)
            return true;
        if(stl_types::any_of(m_format.cmpflg, Comp::BC4, Comp::BC5) &&
           !rgtc_support)
            return true;
        if(stl_types::any_of(m_format.cmpflg, Comp::BC6H, Comp::BC7) &&
           !bptc_support)
            return true;
#else
        Throw(texture_decode_not_available("BCn" NOT_SUPPORTED));
#endif
    }
#if defined(GLEAM_ENABLE_SOFTWARE_PVRTC)
    if(m_format.pixfmt == pix_fmt::ETC1 && !m_features.tex.oes.etc1)
        return true;
    if(m_format.pixfmt == pix_fmt::PVRTC && !m_features.tex.img.pvrtc)
        return true;
#else
    if(m_format.pixfmt == pix_fmt::ETC1 && !m_features.tex.oes.etc1)
        Throw(texture_decode_not_available("ETC1" NOT_SUPPORTED));
    if(m_format.pixfmt == pix_fmt::PVRTC && !m_features.tex.img.pvrtc)
        Throw(texture_decode_not_available("PVRTC" NOT_SUPPORTED));
#endif
    // WebGL2 reads RGB565 uploads via HEAPU16[ptr >>> 1]. If the pixel data
    // is at an odd byte offset in the WASM heap the shift truncates the low
    // bit, swapping bytes within every u16 and producing wrong colors.
    if(m_format.pixfmt == pix_fmt::RGB565 && m_workarounds.tex.requires_aligned)
        return true;

    if(m_format.pixfmt == pix_fmt::ASTC && !m_features.tex.gl.astc &&
       !m_features.tex.khr.astc)
        Throw(texture_decode_not_available("ASTC" NOT_SUPPORTED));
    if(m_format.pixfmt == pix_fmt::ETC2 && !m_features.tex.gl.etc2)
        Throw(texture_decode_not_available("ETC2" NOT_SUPPORTED));

    return false;
}

bool texture_t::software_decode_is_passthrough() const
{
    return m_format.pixfmt == pix_fmt::RGB565 &&
           m_workarounds.tex.requires_aligned;
}

std::optional<PixDesc> texture_t::software_decode_format() const
{
    if(m_format.pixfmt == pix_fmt::BCn && requires_software_decode())
        return PixDesc(pix_fmt::RGBA8);
    return std::nullopt;
}

#if defined(GLEAM_ENABLE_SOFTWARE_BCN)
using soft_swizzle_t = std::array<std::optional<textures::swizzle_t>, 4>;

/* BC4/BC5 as the hardware samples them: (r, 0, 0, 1) and (r, g, 0, 1) */
static void expand_rgtc(
    void (*decode)(const void*, void*, int),
    u32         channels,
    const char* block,
    char*       out,
    u32         out_pitch)
{
    std::array<libc_types::u8, 32> texels{};
    decode(block, texels.data(), static_cast<int>(4 * channels));
    for(u32 y = 0; y < 4; y++)
        for(u32 x = 0; x < 4; x++)
        {
            auto* px = reinterpret_cast<libc_types::u8*>(out + y * out_pitch + x * 4);
            libc_types::u8 const* in = texels.data() + (y * 4 + x) * channels;
            px[0] = in[0];
            px[1] = channels > 1 ? in[1] : libc_types::u8(0);
            px[2] = 0;
            px[3] = 255;
        }
}

/* The swizzle the texture would have applied, on RGBA8 */
static void apply_swizzle(std::vector<char>& rgba, soft_swizzle_t const& swizzle)
{
    using textures::swizzle_t;
    if(std::none_of(swizzle.begin(), swizzle.end(), [](auto const& s) {
           return s.has_value();
       }))
        return;
    for(size_t i = 0; i + 3 < rgba.size(); i += 4)
    {
        std::array<char, 4> in{rgba[i], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
        for(size_t c = 0; c < 4; c++)
        {
            if(!swizzle[c])
                continue;
            switch(*swizzle[c])
            {
            case swizzle_t::red:
                rgba[i + c] = in[0];
                break;
            case swizzle_t::green:
                rgba[i + c] = in[1];
                break;
            case swizzle_t::blue:
                rgba[i + c] = in[2];
                break;
            case swizzle_t::alpha:
                rgba[i + c] = in[3];
                break;
            case swizzle_t::one:
                rgba[i + c] = static_cast<char>(0xFF);
                break;
            case swizzle_t::zero:
                rgba[i + c] = 0;
                break;
            }
        }
    }
}

static std::vector<char> software_decode_bcn(
    PixDesc const&               m_format,
    semantic::Span<const char>&& data,
    size_3d<i32> const&          size,
    soft_swizzle_t const&        swizzle)
{
    using typing::pixels::comp_flags;
    using bcdec_transform_t     = void (*)(const void*, void*, int);
    auto              out_size  = size.volume() * 4u;
    auto              out_pitch = size.w * 4u;
    std::vector<char> out(out_size, 0);
    bcdec_transform_t transform = nullptr;
    auto              blk_size  = BCDEC_BC1_BLOCK_SIZE;

    switch(m_format.cmpflg)
    {
    case comp_flags::BC1:
        transform = bcdec_bc1;
        break;
    case comp_flags::BC2:
        transform = bcdec_bc2;
        blk_size  = BCDEC_BC2_BLOCK_SIZE;
        break;
    case comp_flags::BC3:
        transform = bcdec_bc3;
        blk_size  = BCDEC_BC3_BLOCK_SIZE;
        break;
    case comp_flags::BC7:
        transform = bcdec_bc7;
        blk_size  = BCDEC_BC7_BLOCK_SIZE;
        break;
    case comp_flags::BC4:
    case comp_flags::BC5:
        break;
    default:
        break;
    }

    bool const rgtc = stl_types::any_of(m_format.cmpflg, comp_flags::BC4, comp_flags::BC5);
    if(rgtc)
        blk_size = m_format.cmpflg == comp_flags::BC4 ? BCDEC_BC4_BLOCK_SIZE
                                                      : BCDEC_BC5_BLOCK_SIZE;
    if(!transform && !rgtc)
        Throw(texture_decode_not_implemented(
            "this variation of BCn not implemented"));

    std::vector<u64> aligned;
    data = aligned_blocks(data, aligned);

    /* Whole blocks into a padded image, cropped after: levels below 4x4
     * (and odd sizes) still hold one partial block */
    auto const blk_pitch  = (size.w + 3) / 4;
    auto const blk_rows   = (size.h + 3) / 4;
    auto const pad_pitch  = static_cast<u32>(blk_pitch) * 16u;
    std::vector<char> padded(static_cast<size_t>(pad_pitch) * blk_rows * 4u, 0);
    for(auto y : stl_types::range<int>(blk_rows))
        for(auto x : stl_types::range<int>(blk_pitch))
        {
            auto blk_idx = static_cast<size_t>(y * blk_pitch + x) * blk_size;
            if(blk_idx + blk_size > data.size())
                continue;
            auto* dst = &padded.at(static_cast<size_t>(y) * 4u * pad_pitch + static_cast<size_t>(x) * 16u);
            if(m_format.cmpflg == comp_flags::BC4)
                expand_rgtc(bcdec_bc4, 1, data.subspan(blk_idx, blk_size).data(), dst, pad_pitch);
            else if(m_format.cmpflg == comp_flags::BC5)
                expand_rgtc(bcdec_bc5, 2, data.subspan(blk_idx, blk_size).data(), dst, pad_pitch);
            else
                transform(data.subspan(blk_idx, blk_size).data(), dst, static_cast<int>(pad_pitch));
        }
    for(auto y : stl_types::range<int>(size.h))
        std::copy_n(padded.begin() + static_cast<std::ptrdiff_t>(y) * pad_pitch, out_pitch,
                    out.begin() + static_cast<std::ptrdiff_t>(y) * out_pitch);
    apply_swizzle(out, swizzle);

    Coffee::cDebug(
        "Expanded BCn image from {0} bytes to {1} bytes",
        data.size_bytes(),
        out.size());
    return out;
}
#endif

#if defined(GLEAM_ENABLE_SOFTWARE_BCN)
std::vector<libc_types::u8> texture_t::transcode(
    PixDesc const&             source,
    semantic::Span<const libc_types::u8> data,
    size_3d<i32>               size,
    soft_swizzle_t const&      swizzle) const
{
    if(source.pixfmt != pix_fmt::BCn || m_format.pixfmt != pix_fmt::RGBA8)
        Throw(texture_decode_not_implemented("transcode: only BCn into RGBA8"));
    auto bits = software_decode_bcn(
        source,
        semantic::Span<const char>(reinterpret_cast<const char*>(data.data()), data.size()),
        size,
        swizzle);
    return std::vector<libc_types::u8>(bits.begin(), bits.end());
}
#endif

#if defined(GLEAM_ENABLE_SOFTWARE_PVRTC)
static std::vector<char> software_decode_pvrtc_etc1(
    PixDesc const&               fmt,
    semantic::Span<const char>&& data,
    size_3d<i32> const&          size)
{
    using enum_helpers::feval;
    using typing::pixels::comp_flags;
    std::vector<char> out;
    out.resize(size.w * size.h * 4);
    std::vector<u64> aligned;
    data = aligned_blocks(data, aligned);
    if(fmt.pixfmt == pix_fmt::PVRTC)
        pvr::PVRTDecompressPVRTC(
            data.data(),
            feval(fmt.cmpflg, comp_flags::PVRTC_BPP2) ? 1 : 0,
            size.w,
            size.h,
            reinterpret_cast<uint8_t*>(out.data()));
    else if(fmt.pixfmt == pix_fmt::ETC1)
        pvr::PVRTDecompressETC(data.data(), size.w, size.h, out.data(), 0);
    return out;
}
#endif

#if defined(GLEAM_ENABLE_SOFTWARE_BCN) || \
    defined(GLEAM_ENABLE_SOFTWARE_PVRTC) || defined(COFFEE_EMSCRIPTEN)
std::future<std::vector<char>> texture_t::software_decode(
    semantic::Span<const char>&& data, size_3d<i32> size, i32 mipmap)
{
    using typing::pixels::comp_flags;

    if(!m_decoder_queue)
    {
        if(auto res = rq::runtime_queue::CreateNewThreadQueue(
               "gleam::Texture Decoder Queue");
           res.has_error())
            Throw(
                texture_decode_not_available("failed to spawn decoder queue"));
        else
            m_decoder_queue = res.value();
    }

    (void)mipmap;

#if defined(GLEAM_ENABLE_SOFTWARE_BCN)
    if(m_format.pixfmt == pix_fmt::BCn)
    {
        auto swizzle = m_emulate_swizzle ? m_soft_swizzle : soft_swizzle_t{};
        /* Copied now: `data` is the caller's, gone once upload() returns */
        std::vector<char> owned(data.begin(), data.end());
        auto task = rq::dependent_task<void, std::vector<char>>::CreateSource(
            [fmt = m_format, owned = std::move(owned), size, swizzle]() mutable {
                return software_decode_bcn(
                    fmt, semantic::Span<const char>(owned.data(), owned.size()), size, swizzle);
            });
        auto fut = task->output.get_future();
        auto res = rq::runtime_queue::Queue(m_decoder_queue, std::move(task));
        if(res.has_error())
            Throw(rq::runtime_queue_error("failed to queue BCn decode"));
        return fut;
    }
#endif
#if defined(GLEAM_ENABLE_SOFTWARE_PVRTC)
    if(stl_types::any_of(m_format.pixfmt, pix_fmt::PVRTC, pix_fmt::ETC1))
    {
        std::vector<char> owned(data.begin(), data.end());
        auto task = rq::dependent_task<void, std::vector<char>>::CreateSource(
            [fmt = m_format, owned = std::move(owned), size]() mutable {
                return software_decode_pvrtc_etc1(
                    fmt, semantic::Span<const char>(owned.data(), owned.size()), size);
            });
        auto fut = task->output.get_future();
        auto res = rq::runtime_queue::Queue(m_decoder_queue, std::move(task));
        if(res.has_error())
            Throw(rq::runtime_queue_error("failed to queue PVRTC/ETC1 decode"));
        return fut;
    }
#endif
    if(m_workarounds.tex.requires_aligned)
    {
        // On Emscripten for example, loading RGB565 from addresses not aligned
        // with 2-bytes causes clown vomit
        if(m_format.pixfmt == pix_fmt::RGB565)
        {
            /* Taken now, not on the decoder thread: `data` is a view of the
             * caller's memory, which is free to go away the moment upload()
             * returns. Reading it later gave whatever had reused the heap,
             * which is what turned lightmap pages into noise. The copy also
             * lands on the heap, so its base is malloc-aligned and the
             * HEAPU16 index emscripten computes is exact. */
            std::vector<char> aligned(data.begin(), data.end());
            auto              task =
                rq::dependent_task<void, std::vector<char>>::CreateSource(
                    [aligned = std::move(aligned)]() mutable {
                        return std::move(aligned);
                    });
            auto fut = task->output.get_future();
            auto res =
                rq::runtime_queue::Queue(m_decoder_queue, std::move(task));
            if(res.has_error())
                Throw(rq::runtime_queue_error("failed to queue RGB565 decode"));
            return fut;
        }
    }

    Throw(texture_decode_not_implemented(
        "attempted doing software decode, but no implementation found"));
}
#endif

} // namespace gleam
