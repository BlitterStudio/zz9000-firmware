#include "GenericMemoryBusConnector.hpp"
#include "RIXGL.hpp"
#include "Vtop.h"
#include "gl.h"
#include "glu.h"
#if defined(HARNESS_DEVICE_DATA_UPLOADER)
#include "renderer/devicedatauploader/DeviceDataUploader.hpp"
#endif
#if defined(HARNESS_PINNED_BAND_DISPATCH)
#include "renderer/threadedvertextransformer/ThreadedVertexTransformer.hpp"
#endif
#include "threadrunner/NoThreadRunner.hpp"
#include "verilated.h"
#if defined(HARNESS_TRACE)
#include "verilated_vcd_c.h"
#endif
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
constexpr uint32_t kWidth = HARNESS_WIDTH;
constexpr uint32_t kHeight = HARNESS_HEIGHT;
constexpr uint32_t kBandPixels = 1U << HARNESS_BAND_LG;
constexpr uint32_t kSmokeEdge = 128;
static_assert(kSmokeEdge * kSmokeEdge <= kBandPixels);
constexpr uint32_t kWorldTriangles = 2048;
constexpr uint32_t kParticles = 256;
constexpr uint32_t kTextureEdge = 16;

uint64_t fnv1a(const std::vector<uint8_t>& bytes)
{
    uint64_t hash = 14695981039346656037ULL;
    for (uint8_t byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    return hash;
}

#if defined(HARNESS_PINNED_BAND_DISPATCH)
constexpr auto kTxBuffers = 2 * rr::RenderConfig::getDisplayLines() + 1;
// The mipmapped floor can submit more than 128 KiB of triangles to one band.
constexpr uint32_t kTxBufferBytes = 256 * 1024;
#else
constexpr auto kTxBuffers = 33;
constexpr uint32_t kTxBufferBytes = 128 * 1024;
#endif
static_assert(kTxBuffers <= UINT8_MAX);

class MeasuredVerilatorBus final : public rr::GenericMemoryBusConnector<kTxBuffers, kTxBufferBytes> {
public:
    MeasuredVerilatorBus(uint32_t width, uint32_t height)
        : m_framebuffer(width * height * 3)
    {
#if defined(HARNESS_TRACE)
        Verilated::traceEverOn(true);
        m_top.trace(&m_trace, 99);
        m_trace.open("/out/e3.vcd");
#endif
        m_top.m_framebuffer_axis_tready = 1;
#if defined(HARNESS_SPLIT_DISPLAY_LIST_MEMORY)
        m_top.m_cmd_resp_axis_tready = 0;
        m_top.s_cmd_axis_tlast = 0;
#endif
        m_top.s_cmd_axis_tvalid = 0;
        m_top.resetn = 0;
        clk();
        clk();
        m_top.resetn = 1;
        clk();
    }

    ~MeasuredVerilatorBus() override
    {
#if defined(HARNESS_TRACE)
        m_trace.close();
#endif
        m_top.final();
    }

#if defined(HARNESS_SPLIT_DISPLAY_LIST_MEMORY)
#if defined(HARNESS_WRITE_OFFSET)
    void writeData(const uint8_t index, const uint32_t size, const uint32_t offset) override
    {
        writeWords(reinterpret_cast<const uint32_t*>(m_dlMemTx[index].data() + offset), size);
    }
#else
    void writeData(const uint8_t index, const uint32_t size) override
    {
        writeWords(reinterpret_cast<const uint32_t*>(m_dlMemTx[index].data()), size);
    }
#endif

    void readData(const uint8_t index, const uint32_t size) override
    {
        uint32_t* words = reinterpret_cast<uint32_t*>(m_dlMemRx[index].data());
        m_top.m_cmd_resp_axis_tready = 1;
        for (uint32_t word = 0; word < size / sizeof(*words);) {
            if (m_top.m_cmd_resp_axis_tvalid) {
                words[word++] = m_top.m_cmd_resp_axis_tdata;
            }
            clk();
        }
        m_top.m_cmd_resp_axis_tready = 0;
    }

    void blockUntilTransferIsComplete() override { }
#else
    void writeData(const uint8_t index, const uint32_t size) override
    {
        writeWords(reinterpret_cast<const uint32_t*>(m_dlMem[index].data()), size);
    }

    void blockUntilWriteComplete() override { }
#endif

    void beginFrame()
    {
        m_frameStartCycles = m_cycles;
        m_commandBytes = 0;
        m_targetCompletedFrames = m_completedFrames + 1;
        m_commandSimulationTime = {};
    }

    void waitForFrame()
    {
        constexpr uint64_t kCycleLimit = 20000000ULL;
        while (m_completedFrames < m_targetCompletedFrames) {
            if (m_cycles - m_frameStartCycles > kCycleLimit) {
                std::ostringstream diagnostic;
                diagnostic << "RasterIX framebuffer stream exceeded " << kCycleLimit
                           << " cycles (cmd_ready=" << static_cast<unsigned>(m_top.s_cmd_axis_tready)
                           << ", fb_valid=" << static_cast<unsigned>(m_top.m_framebuffer_axis_tvalid)
                           << ", fb_last=" << static_cast<unsigned>(m_top.m_framebuffer_axis_tlast)
                           << ", captured_bytes=" << m_streamAddress << ')';
                throw std::runtime_error(diagnostic.str());
            }
            clk();
        }
    }

    uint64_t frameCycles() const { return m_cycles - m_frameStartCycles; }
    uint64_t commandBytes() const { return m_commandBytes; }
    auto commandSimulationTime() const { return m_commandSimulationTime; }
    const std::vector<uint8_t>& framebuffer() const { return m_framebuffer; }

private:
    void writeWords(const uint32_t* words, const uint32_t size)
    {
        m_commandBytes += size;
        const auto start = std::chrono::steady_clock::now();
#if defined(HARNESS_TRACE)
        for (uint32_t index = 0; index < size / sizeof(*words); ++index) {
            if ((words[index] & 0xf0000000U) == 0x20000000U) {
                std::cerr << "framebuffer_cmd word=" << index << " value=0x"
                          << std::hex << words[index] << std::dec << '\n';
            }
        }
#endif
        const uint64_t startCycles = m_cycles;
        uint64_t lastWordCycle = startCycles;
        for (uint32_t word = 0; word < size / sizeof(*words);) {
            if (m_cycles - lastWordCycle > 200000ULL) {
                std::ostringstream diagnostic;
                diagnostic << "RasterIX command stream stalled for " << (m_cycles - lastWordCycle)
                           << " cycles without accepting a word (word=" << word << '/' << size / sizeof(*words)
                           << ", total_cycles=" << (m_cycles - startCycles)
                           << ", cmd_ready=" << static_cast<unsigned>(m_top.s_cmd_axis_tready)
                           << ", fb_valid=" << static_cast<unsigned>(m_top.m_framebuffer_axis_tvalid)
                           << ", initial_words=";
                for (uint32_t initial = 0; initial < 10 && initial < size / sizeof(*words); ++initial) {
                    diagnostic << (initial == 0 ? "" : ":") << std::hex << words[initial] << std::dec;
                }
                diagnostic << ", recent_words=";
                const uint32_t recentStart = word > 5U ? word - 5U : 0U;
                for (uint32_t recent = recentStart; recent < word && recent < size / sizeof(*words); ++recent) {
                    diagnostic << (recent == recentStart ? "" : ":") << std::hex << words[recent] << std::dec;
                }
                diagnostic << ')';
                throw std::runtime_error(diagnostic.str());
            }
            if (m_top.s_cmd_axis_tready) {
                m_top.s_cmd_axis_tdata = words[word++];
                m_top.s_cmd_axis_tvalid = 1;
                lastWordCycle = m_cycles + 1;
            }
            clk();
        }
        m_top.s_cmd_axis_tvalid = 0;
        m_commandSimulationTime += std::chrono::steady_clock::now() - start;
    }
    void clk()
    {
        m_top.contextp()->timeInc(10U);
        m_top.aclk = 1;
        m_top.eval();
        m_top.aclk = 0;
        m_top.eval();
#if defined(HARNESS_TRACE)
        if (m_cycles < 1000U || m_cycles >= 198000U) {
            m_trace.dump(m_top.contextp()->time());
        }
#endif
        ++m_cycles;
        if (!m_top.resetn) {
            return;
        }
        if (m_top.m_framebuffer_axis_tvalid) {
            // The pinned top emits one RGB565 pixel per beat; older tops can emit two.
            constexpr auto pixelsPerBeat = sizeof(m_top.m_framebuffer_axis_tdata) / sizeof(uint16_t);
            static_assert(pixelsPerBeat == 1 || pixelsPerBeat == 2);
            if (m_streamAddress + 3 * pixelsPerBeat > m_framebuffer.size()) {
                throw std::runtime_error("RasterIX framebuffer stream exceeds the frame size");
            }
            const uint32_t packedPixels = m_top.m_framebuffer_axis_tdata;
            for (std::size_t lane = 0; lane < pixelsPerBeat; ++lane) {
                const uint16_t pixel = (packedPixels >> (lane * 16)) & 0xffff;
                m_framebuffer[m_streamAddress++] = static_cast<uint8_t>(((pixel >> 11) & 0x1f) * 255 / 31);
                m_framebuffer[m_streamAddress++] = static_cast<uint8_t>(((pixel >> 5) & 0x3f) * 255 / 63);
                m_framebuffer[m_streamAddress++] = static_cast<uint8_t>((pixel & 0x1f) * 255 / 31);
            }
            if (m_top.m_framebuffer_axis_tlast) {
                if (m_streamAddress != m_framebuffer.size()) {
                    throw std::runtime_error("RasterIX framebuffer stream ended before the frame was complete");
                }
                m_streamAddress = 0;
                ++m_completedFrames;
            }
        }
    }

    Vtop m_top {new VerilatedContext};
    std::vector<uint8_t> m_framebuffer;
    uint64_t m_cycles {};
    uint64_t m_frameStartCycles {};
    uint64_t m_commandBytes {};
    std::chrono::steady_clock::duration m_commandSimulationTime {};
    uint64_t m_completedFrames {};
    uint64_t m_targetCompletedFrames {};
    std::size_t m_streamAddress {};
#if defined(HARNESS_TRACE)
    VerilatedVcdC m_trace;
#endif
};

struct Result {
    std::string scene;
    uint64_t cycles {};
    uint64_t commandBytes {};
    double frontendMilliseconds {};
    uint64_t hash {};
};

uint32_t nextRandom(uint32_t& state)
{
    state = state * 1664525U + 1013904223U;
    return state;
}

constexpr uint32_t kParticleSeed = 0x10203040U;

struct Particle {
    uint32_t x, y, side;
};

Particle nextParticle(uint32_t& seed)
{
    return {nextRandom(seed) % kWidth, nextRandom(seed) % kHeight, 6 + nextRandom(seed) % 18};
}

void submitTexturedQuad(float x0, float y0, float x1, float y1, float z, bool secondTmu)
{
    glBegin(GL_TRIANGLES);
    for (const auto& vertex : std::array<std::array<float, 4>, 6> {{
             {{x0, y0, 0.0f, 0.0f}}, {{x1, y0, 1.0f, 0.0f}}, {{x1, y1, 1.0f, 1.0f}},
             {{x0, y0, 0.0f, 0.0f}}, {{x1, y1, 1.0f, 1.0f}}, {{x0, y1, 0.0f, 1.0f}},
         }}) {
        glTexCoord2f(vertex[2], vertex[3]);
        if (secondTmu) {
            glMultiTexCoord2f(GL_TEXTURE1, vertex[2] * 4.0f, vertex[3] * 4.0f);
        }
        glVertex3f(vertex[0], vertex[1], z);
    }
    glEnd();
}

void setOrtho(uint32_t width, uint32_t height)
{
    glViewport(0, 0, width, height);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    // The scenes submit positive distances from the near plane.
    glOrtho(0, width, 0, height, 0, -1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
}

template <typename Draw>
Result renderFrame(MeasuredVerilatorBus& bus, std::string name, Draw draw)
{
    bus.beginFrame();
    const auto start = std::chrono::steady_clock::now();
    draw();
    rr::RIXGL::getInstance().swapDisplayList();
    const auto submitTime = std::chrono::steady_clock::now() - start - bus.commandSimulationTime();
    bus.waitForFrame();
    return {std::move(name), bus.frameCycles(), bus.commandBytes(),
        std::chrono::duration<double, std::milli>(submitTime).count(), fnv1a(bus.framebuffer())};
}

using Rgb = std::array<uint8_t, 3>;
constexpr Rgb kRed {255, 0, 0}, kGreen {0, 255, 0}, kBlue {0, 0, 255}, kYellow {255, 255, 0};

template <typename Expected>
void verifyPixels(const MeasuredVerilatorBus& bus, uint32_t width, uint32_t height, const char* name, Expected expected)
{
    const auto& frame = bus.framebuffer();
    std::size_t offset = 0;
    for (uint32_t y = height; y-- > 0;) {
        for (uint32_t x = 0; x < width; ++x, offset += 3) {
            const Rgb got {frame[offset], frame[offset + 1], frame[offset + 2]};
            const Rgb want = expected(x, y);
            if (got != want) {
                std::ostringstream error;
                error << name << " at (" << x << ',' << y << "): RGB "
                      << +got[0] << ',' << +got[1] << ',' << +got[2] << " != "
                      << +want[0] << ',' << +want[1] << ',' << +want[2];
                throw std::runtime_error(error.str());
            }
        }
    }
}

std::vector<Result> verifyBands(MeasuredVerilatorBus& bus, uint32_t width, uint32_t height)
{
    setOrtho(width, height);
    std::vector<Result> results;
    results.push_back(renderFrame(bus, "verify_clear", [] {
        glClearColor(1, 0, 0, 1);
        glClearDepth(1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }));
    verifyPixels(bus, width, height, "full red clear", [](uint32_t, uint32_t) { return kRed; });

    results.push_back(renderFrame(bus, "verify_depth", [&] {
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glDepthFunc(GL_LESS);
        glColor4f(0, 1, 0, 1);
        submitTexturedQuad(32, 2, 96, height - 2, 0.25f, false);
        glColor4f(0, 0, 1, 1);
        submitTexturedQuad(16, 1, 112, height - 1, 0.75f, false);
    }));
    verifyPixels(bus, width, height, "band-crossing depth", [&](uint32_t x, uint32_t y) {
        if (x >= 32 && x < 96 && y >= 2 && y < height - 2)
            return kGreen;
        if (x >= 16 && x < 112 && y >= 1 && y < height - 1)
            return kBlue;
        return kRed;
    });

    results.push_back(renderFrame(bus, "verify_scissor", [&] {
        // Return to the first (red) color buffer and preserve pixels outside the scissor.
        glEnable(GL_SCISSOR_TEST);
        glScissor(120, 3, 24, height - 6);
        glClearColor(1, 1, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }));
    verifyPixels(bus, width, height, "scissored clear and color-buffer reload", [&](uint32_t x, uint32_t y) {
        return x >= 120 && x < 144 && y >= 3 && y < height - 3 ? kYellow : kRed;
    });
    return results;
}

Rgb scenePixel(const std::vector<uint8_t>& frame, uint32_t x, uint32_t y)
{
    const auto i = ((kHeight - 1 - y) * kWidth + x) * 3;
    return {frame[i], frame[i + 1], frame[i + 2]};
}

void verifyFill(const std::vector<uint8_t>& frame)
{
    // Linear filtering stays within the checker colors, allowing packed-color quantization.
    for (std::size_t i = 0; i < frame.size(); i += 3) {
        if (frame[i] < 55 || frame[i] > 235 || frame[i + 1] < 35 || frame[i + 1] > 170
            || frame[i + 2] < 175 || frame[i + 2] > 250) {
            throw std::runtime_error("fill checker did not cover pixel " + std::to_string(i / 3));
        }
    }
    for (uint32_t y = 0; y < 4; ++y) {
        for (uint32_t x = 0; x < 4; ++x) {
            const auto [r, g, b] = scenePixel(frame, (2 * x + 1) * kWidth / 8, (2 * y + 1) * kHeight / 8);
            const bool light = (x + y) % 2;
            if (light ? (r < 175 || g < 125 || b > 210) : (r > 100 || g > 85 || b < 215)) {
                throw std::runtime_error("fill checker color mismatch at cell (" + std::to_string(x)
                                         + ',' + std::to_string(y) + ')');
            }
        }
    }
}

void verifyParticles(const std::vector<uint8_t>& frame)
{
    // The fifth seeded particle does not overlap another sprite or either HUD quad.
    uint32_t seed = kParticleSeed;
    for (uint32_t i = 0; i < 4; ++i)
        nextParticle(seed);
    const auto [x, y, side] = nextParticle(seed);
    const auto background = scenePixel(frame, 0, 0);
    const auto center = scenePixel(frame, x + side / 2, y + side / 2);
    if (scenePixel(frame, x, y) != background || center[0] < 55 || center[0] > 105
        || center[1] < 25 || center[1] > 60 || center[2] > 25) {
        throw std::runtime_error("particle oracle expected a transparent corner and a blended center");
    }
    for (const auto& hud : {scenePixel(frame, 160, 25), scenePixel(frame, 540, 450)}) {
        if (hud[0] < 150 || hud[0] > 215 || hud[1] < 110 || hud[1] > 170
            || hud[2] < 35 || hud[2] > 80) {
            throw std::runtime_error("particle oracle expected color from both translucent HUD quads");
        }
    }
}

class Scenes {
public:
    explicit Scenes(bool twoTmus)
        : m_twoTmus(twoTmus)
    {
        createTextures();
    }

    void fill()
    {
        setup2D();
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        bindTexture(m_baseTexture, 0);
        submitTexturedQuad(0, 0, kWidth, kHeight, 0.5f, false);
    }

    void quakeWorld()
    {
        setup2D();
        glClearColor(0.08f, 0.08f, 0.1f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        bindTexture(m_baseTexture, 0);
        if (m_twoTmus) {
            bindTexture(m_lightTexture, 1);
            glActiveTexture(GL_TEXTURE1);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            glActiveTexture(GL_TEXTURE0);
            drawWorldTriangles(true);
            glActiveTexture(GL_TEXTURE1);
            glDisable(GL_TEXTURE_2D);
            glActiveTexture(GL_TEXTURE0);
        } else {
            drawWorldTriangles(false);
            glDepthFunc(GL_EQUAL);
            glDepthMask(GL_FALSE);
            glEnable(GL_BLEND);
            glBlendFunc(GL_DST_COLOR, GL_ZERO);
            bindTexture(m_lightTexture, 0);
            drawWorldTriangles(false);
            glDisable(GL_BLEND);
            glDepthMask(GL_TRUE);
            glDepthFunc(GL_LESS);
        }
    }

    void particlesHud()
    {
        setup2D();
        glClearColor(0.02f, 0.03f, 0.06f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        bindTexture(m_alphaTexture, 0);
        glDepthMask(GL_FALSE);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        uint32_t seed = kParticleSeed;
        for (uint32_t i = 0; i < kParticles; ++i) {
            const auto [x, y, side] = nextParticle(seed);
            glColor4f(1.0f, 0.65f + static_cast<float>(i % 4) * 0.1f, 0.2f, 0.35f);
            submitTexturedQuad(x, y, x + side, y + side, 0.2f, false);
        }
        glColor4f(1, 1, 1, 0.8f);
        submitTexturedQuad(8, 8, 312, 42, 0.1f, false);
        submitTexturedQuad(460, 430, 632, 472, 0.1f, false);
        glDisable(GL_BLEND);
        glDepthMask(GL_TRUE);
        glColor4f(1, 1, 1, 1);
    }

    void mipmappedFloor()
    {
        glColor4f(1, 1, 1, 1);
        glDisable(GL_BLEND);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glDepthFunc(GL_LESS);
        glViewport(0, 0, kWidth, kHeight);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        gluPerspective(68.0, static_cast<double>(kWidth) / kHeight, 0.25, 100.0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        gluLookAt(0.0, 3.2, 5.5, 0.0, 0.0, -8.0, 0.0, 1.0, 0.0);
        glClearColor(0.08f, 0.11f, 0.16f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        bindTexture(m_mipTexture, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        constexpr int kX = 32;
        constexpr int kZ = 32;
        glBegin(GL_TRIANGLES);
        for (int z = 0; z < kZ; ++z) {
            for (int x = 0; x < kX; ++x) {
                const float x0 = -20.0f + 40.0f * x / kX;
                const float x1 = -20.0f + 40.0f * (x + 1) / kX;
                const float z0 = -1.0f - 40.0f * z / kZ;
                const float z1 = -1.0f - 40.0f * (z + 1) / kZ;
                const float s0 = static_cast<float>(x) / 2.0f;
                const float s1 = static_cast<float>(x + 1) / 2.0f;
                const float t0 = static_cast<float>(z) / 2.0f;
                const float t1 = static_cast<float>(z + 1) / 2.0f;
                for (const auto& v : std::array<std::array<float, 5>, 6> {{
                         {{x0, 0, z0, s0, t0}}, {{x1, 0, z0, s1, t0}}, {{x1, 0, z1, s1, t1}},
                         {{x0, 0, z0, s0, t0}}, {{x1, 0, z1, s1, t1}}, {{x0, 0, z1, s0, t1}},
                     }}) {
                    glTexCoord2f(v[3], v[4]);
                    glVertex3f(v[0], v[1], v[2]);
                }
            }
        }
        glEnd();
    }

private:
    void setup2D()
    {
        glDisable(GL_BLEND);
        glEnable(GL_DEPTH_TEST);
        glDepthMask(GL_TRUE);
        glDepthFunc(GL_LESS);
        setOrtho(kWidth, kHeight);
        glColor4f(1, 1, 1, 1);
        glActiveTexture(GL_TEXTURE0);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    }

    void bindTexture(GLuint texture, uint32_t unit)
    {
        glActiveTexture(GL_TEXTURE0 + unit);
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, texture);
        glActiveTexture(GL_TEXTURE0);
    }

    void drawWorldTriangles(bool secondTmu)
    {
        uint32_t seed = 0x71625341U;
        glBegin(GL_TRIANGLES);
        for (uint32_t i = 0; i < kWorldTriangles; ++i) {
            const float centerX = static_cast<float>(nextRandom(seed) % kWidth);
            const float centerY = static_cast<float>(nextRandom(seed) % kHeight);
            const float halfW = 8.0f + static_cast<float>(nextRandom(seed) % 13);
            const float halfH = 8.0f + static_cast<float>(nextRandom(seed) % 13);
            const float depth = 0.05f + static_cast<float>(nextRandom(seed) % 800) / 1000.0f;
            const float phase = static_cast<float>(nextRandom(seed) & 255) / 255.0f;
            const std::array<std::array<float, 4>, 3> triangle {{
                {{centerX - halfW, centerY - halfH, phase, 0.0f}},
                {{centerX + halfW, centerY - halfH, 1.0f, phase}},
                {{centerX, centerY + halfH, phase, 1.0f}},
            }};
            for (const auto& vertex : triangle) {
                glTexCoord2f(vertex[2], vertex[3]);
                if (secondTmu) {
                    glMultiTexCoord2f(GL_TEXTURE1, vertex[2] * 4.0f, vertex[3] * 4.0f);
                }
                glVertex3f(vertex[0], vertex[1], depth);
            }
        }
        glEnd();
    }

    void createTextures()
    {
        std::vector<uint8_t> checker(kTextureEdge * kTextureEdge * 4);
        std::vector<uint8_t> light(kTextureEdge * kTextureEdge * 4);
        std::vector<uint8_t> alpha(kTextureEdge * kTextureEdge * 4);
        for (uint32_t y = 0; y < kTextureEdge; ++y) {
            for (uint32_t x = 0; x < kTextureEdge; ++x) {
                const std::size_t offset = (y * kTextureEdge + x) * 4;
                const uint8_t c = ((x / 4) ^ (y / 4)) & 1 ? 210 : 72;
                checker[offset] = c;
                checker[offset + 1] = static_cast<uint8_t>(c * 3 / 4);
                checker[offset + 2] = static_cast<uint8_t>(255 - c / 3);
                checker[offset + 3] = 255;
                const uint8_t l = static_cast<uint8_t>(80 + ((x ^ y) & 63));
                light[offset] = l;
                light[offset + 1] = l;
                light[offset + 2] = l;
                light[offset + 3] = 255;
                constexpr int radius = kTextureEdge / 2;
                const int dx = static_cast<int>(x) - radius;
                const int dy = static_cast<int>(y) - radius;
                const uint8_t a = (dx * dx + dy * dy < radius * radius) ? 220 : 0;
                alpha[offset] = 255;
                alpha[offset + 1] = 180;
                alpha[offset + 2] = 80;
                alpha[offset + 3] = a;
            }
        }
        glGenTextures(1, &m_baseTexture);
        glGenTextures(1, &m_lightTexture);
        glGenTextures(1, &m_alphaTexture);
        glGenTextures(1, &m_mipTexture);
        uploadTexture(m_baseTexture, checker, false);
        uploadTexture(m_lightTexture, light, false);
        uploadTexture(m_alphaTexture, alpha, false);
        uploadTexture(m_mipTexture, checker, true);
    }

    void uploadTexture(GLuint texture, const std::vector<uint8_t>& pixels, bool mipmapped)
    {
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mipmapped ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
        if (!mipmapped) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kTextureEdge, kTextureEdge, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            return;
        }
        std::vector<uint8_t> levelPixels = pixels;
        for (uint32_t edge = kTextureEdge, level = 0;; ++level, edge /= 2) {
            glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, edge, edge, 0, GL_RGBA, GL_UNSIGNED_BYTE, levelPixels.data());
            if (edge == 1) {
                break;
            }
            std::vector<uint8_t> next((edge / 2) * (edge / 2) * 4);
            for (uint32_t y = 0; y < edge / 2; ++y) {
                for (uint32_t x = 0; x < edge / 2; ++x) {
                    for (uint32_t channel = 0; channel < 4; ++channel) {
                        const std::size_t source = ((y * 2) * edge + x * 2) * 4 + channel;
                        next[(y * (edge / 2) + x) * 4 + channel] = static_cast<uint8_t>(
                            (levelPixels[source] + levelPixels[source + 4] + levelPixels[source + edge * 4] + levelPixels[source + edge * 4 + 4]) / 4);
                    }
                }
            }
            levelPixels.swap(next);
        }
    }

    bool m_twoTmus;
    GLuint m_baseTexture {};
    GLuint m_lightTexture {};
    GLuint m_alphaTexture {};
    GLuint m_mipTexture {};
};

void writePpm(const std::filesystem::path& path, const std::vector<uint8_t>& framebuffer)
{
    std::ofstream image(path, std::ios::binary);
    image << "P6\n" << kWidth << " " << kHeight << "\n255\n";
    image.write(reinterpret_cast<const char*>(framebuffer.data()), static_cast<std::streamsize>(framebuffer.size()));
}


void writeResults(const std::filesystem::path& path, const std::vector<Result>& results, uint32_t tmuCount,
                  uint32_t width, uint32_t height)
{
#if defined(HARNESS_PINNED_BAND_DISPATCH)
    const auto bands = rr::RenderConfig::getDisplayLines(width, height);
#else
    const uint32_t bands = (width * height + kBandPixels - 1) / kBandPixels;
#endif
    std::ofstream json(path);
    json << "{\n  \"upstream_commit\": \"9269a01c9bd4c3342bfa70ef8e3cdd751c15c6d0\",\n"
         << "  \"width\": " << width << ",\n  \"height\": " << height << ",\n"
         << "  \"tmu_count\": " << tmuCount << ",\n  \"clock_hz\": 100000000,\n"
         << "  \"internal_band_pixels\": " << kBandPixels << ",\n  \"band_count\": " << bands << ",\n"
         << "  \"scenes\": [\n";
    for (std::size_t i = 0; i < results.size(); ++i) {
        const Result& result = results[i];
        const double fps = 100000000.0 / static_cast<double>(result.cycles);
        const double perBand = static_cast<double>(result.cycles) / bands;
        json << "    {\"name\": \"" << result.scene << "\", \"cycles\": " << result.cycles
             << ", \"fps_at_100mhz\": " << std::fixed << std::setprecision(3) << fps
             << ", \"command_bytes\": " << result.commandBytes
             << ", \"frontend_ms_x86\": " << std::setprecision(6) << result.frontendMilliseconds
             << ", \"bands\": " << bands << ", \"average_cycles_per_band\": " << std::setprecision(3) << perBand
             << ", \"frame_fnv1a64\": \"" << std::hex << std::setw(16) << std::setfill('0') << result.hash
             << std::dec << std::setfill(' ') << "\"}" << (i + 1 == results.size() ? "\n" : ",\n");
    }
    json << "  ]\n}\n";
}

enum class Backend { Gl, Clear, Smoke, Verify };

struct Options {
    uint32_t tmuCount {};
    std::filesystem::path output;
    Backend backend {Backend::Gl};
};

Options parseArguments(int argc, char** argv)
{
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument.rfind("+verilator+", 0) == 0) {
            continue;
        }
        if (argument == "--tmu" && i + 1 < argc) {
            options.tmuCount = static_cast<uint32_t>(std::stoul(argv[++i]));
        } else if (argument == "--output" && i + 1 < argc) {
            options.output = argv[++i];
        } else if (argument == "--backend" && i + 1 < argc) {
            const std::string backend = argv[++i];
            if (backend == "gl") {
                options.backend = Backend::Gl;
            } else if (backend == "clear") {
                options.backend = Backend::Clear;
            } else if (backend == "smoke") {
                options.backend = Backend::Smoke;
            } else if (backend == "verify") {
                options.backend = Backend::Verify;
            } else {
                throw std::runtime_error("unknown backend");
            }
        } else {
            throw std::runtime_error("usage: rasterix_harness --tmu <1|2> --output <directory> [--backend gl|clear|smoke|verify]");
        }
    }
    if ((options.tmuCount != 1 && options.tmuCount != 2) || options.output.empty()) {
        throw std::runtime_error("usage: rasterix_harness --tmu <1|2> --output <directory>");
    }
    return options;
}

} // namespace

int main(int argc, char** argv)
{
    try {
        Verilated::commandArgs(argc, argv);
        const Options options = parseArguments(argc, argv);
        const bool smoke = options.backend == Backend::Smoke;
        const uint32_t width = smoke ? kSmokeEdge : kWidth;
        const uint32_t height = smoke ? kSmokeEdge : kHeight;
#if defined(HARNESS_DEVICE_DATA_UPLOADER) && !defined(HARNESS_PINNED_BAND_DISPATCH)
        if (width * height > kBandPixels) {
            throw std::runtime_error("RasterIX GL workload needs multiple IF bands, but the direct uploader "
                                     "does not dispatch bands; use --backend smoke for the one-band check");
        }
#endif
        std::filesystem::create_directories(options.output / "frames");
        const auto busStorage = std::make_unique<MeasuredVerilatorBus>(width, height);
        auto& bus = *busStorage;
        rr::NoThreadRunner worker;
        rr::NoThreadRunner upload;
#if defined(HARNESS_DEVICE_DATA_UPLOADER)
        rr::devicedatauploader::DeviceDataUploader device {bus};
#if defined(HARNESS_PINNED_BAND_DISPATCH)
        const auto dispatcher = std::make_unique<rr::threadedvertextransformer::ThreadedVertexTransformer>(device, worker, upload);
        rr::RIXGL::createInstance(*dispatcher);
#else
        rr::RIXGL::createInstance(device);
#endif
#else
        rr::RIXGL::createInstance(bus, worker, upload);
#endif
        rr::RIXGL::getInstance().setRenderResolution(width, height);
        if (options.backend != Backend::Gl) {
            std::vector<Result> results;
            const char* prefix;
            if (options.backend == Backend::Verify) {
                prefix = "results-verify-tmu";
                results = verifyBands(bus, width, height);
            } else {
                prefix = smoke ? "results-smoke-tmu" : "results-clear-tmu";
                results.push_back(renderFrame(bus, smoke ? "gl_clear_smoke" : "gl_clear", [&] {
                    glClearColor(smoke ? 1.0f : 0.0f, 0.0f, 0.0f, 1.0f);
                    glClearDepth(1.0);
                    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                }));
                if (smoke)
                    verifyPixels(bus, width, height, "smoke", [](uint32_t, uint32_t) { return kRed; });
            }
            writeResults(options.output / (prefix + std::to_string(options.tmuCount) + ".json"),
                         results, options.tmuCount, width, height);
            rr::RIXGL::destroy();
            return 0;
        }

        Scenes scenes {options.tmuCount == 2};
        // Prime texture uploads, the display-list rotation, and the pipeline; do not report this cold work.
        bus.beginFrame();
        scenes.fill();
        rr::RIXGL::getInstance().swapDisplayList();
        bus.waitForFrame();

        std::vector<Result> results;
        const std::array<std::pair<std::string, void (Scenes::*)()>, 4> tests {{
            {"fill", &Scenes::fill},
            {"quake_world", &Scenes::quakeWorld},
            {"particles_hud", &Scenes::particlesHud},
            {"mipmapped_floor", &Scenes::mipmappedFloor},
        }};
        for (const auto& [name, draw] : tests) {
            results.push_back(renderFrame(bus, name, [&] { (scenes.*draw)(); }));
            if (draw == &Scenes::fill)
                verifyFill(bus.framebuffer());
            else if (draw == &Scenes::particlesHud)
                verifyParticles(bus.framebuffer());
            writePpm(options.output / "frames" / ("tmu" + std::to_string(options.tmuCount) + "_" + name + ".ppm"), bus.framebuffer());
        }
        writeResults(options.output / ("results-tmu" + std::to_string(options.tmuCount) + ".json"),
                     results, options.tmuCount, width, height);
        rr::RIXGL::destroy();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "rasterix_harness: " << error.what() << "\n";
        return 1;
    }
}
