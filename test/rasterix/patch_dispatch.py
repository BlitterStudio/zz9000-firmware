#!/usr/bin/env python3
"""Use exact, full-width row bands in the pinned RasterIX GL frontend."""
import subprocess
import sys
from pathlib import Path

root = Path(sys.argv[1])
pin = "9269a01c9bd4c3342bfa70ef8e3cdd751c15c6d0"
revision = subprocess.check_output(["git", "-C", root, "rev-parse", "HEAD"], text=True).strip()
if revision != pin:
    raise SystemExit(f"IF band patch requires RasterIX {pin}, found {revision}")


def replace(old, new):
    global source
    if source.count(old) != 1:
        raise SystemExit(f"{path}: expected one occurrence of {old!r}")
    source = source.replace(old, new)


def section(start, end, replacement):
    first = source.index(start)
    last = source.index(end, first + len(start))
    replace(source[first:last], replacement)


def load(relative):
    global path, source
    path = root / "lib/gl" / relative
    source = path.read_text()


load("RenderConfigs.hpp")
replace("""        constexpr std::size_t MAX_FRAMEBUFFER_SIZE = MAX_DISPLAY_WIDTH * MAX_DISPLAY_HEIGHT;
        if constexpr (MAX_FRAMEBUFFER_SIZE == FRAMEBUFFER_SIZE_IN_PIXEL)
        {
            return 1;
        }
        return (MAX_FRAMEBUFFER_SIZE / FRAMEBUFFER_SIZE_IN_PIXEL) + 1;""", """        return getDisplayLines(MAX_DISPLAY_WIDTH, MAX_DISPLAY_HEIGHT);
    }

    static constexpr std::size_t getDisplayLines(std::size_t width, std::size_t height)
    {
        const std::size_t rows = FRAMEBUFFER_SIZE_IN_PIXEL / width;
        return (height + rows - 1) / rows;""")
path.write_text(source)

# Renderer starts writing to COLOR_BUFFER_LOC_1. The first swap must select LOC_2.
load("renderer/Renderer.hpp")
replace("    bool m_selectedColorBuffer { true };", "    bool m_selectedColorBuffer { false };")
path.write_text(source)

load("renderer/commands/FramebufferCmd.hpp")
section("        // Note: size is in 16 bit pixel", "    }\n", """        // IF commands and the simulated display reader accept exact pixel counts.
        m_op |= (static_cast<uint32_t>(size) & OP_FRAMEBUFFER_SIZE_MASK) << OP_FRAMEBUFFER_SIZE_POS;
""")
path.write_text(source)

load("renderer/displaylist/DisplayListDispatcher.hpp")
replace("#include <stdint.h>", "#include <algorithm>\n#include <stdint.h>")
replace("public:\n    DisplayListDispatcher", """public:
    struct Band
    {
        std::size_t width;
        std::size_t rows;
        std::size_t yStart;
        std::size_t memoryRow;

        std::size_t pixels() const { return width * rows; }
        std::size_t byteOffset() const { return 2 * width * memoryRow; }
    };

    DisplayListDispatcher""")
section("    template <typename Factory, typename Pred>\n    bool addCommandWithFactory_if", "    static constexpr bool singleList()", """    template <typename Factory, typename Pred>
    bool addCommandWithFactory_if(const Factory& commandFactory, const Pred& pred)
    {
        return displayListLooper([&](auto& dispatcher, std::size_t index, const Band& band)
            { return !pred(band) || dispatcher.addCommand(index, commandFactory(band)); });
    }

    template <typename Function>
    bool displayListLooper(const Function& func)
    {
        for (std::size_t row = 0, i = 0; i < m_displayLines; ++i, row += m_rowsPerBand)
        {
            const std::size_t rows = std::min(m_rowsPerBand, m_yResolution - row);
            const Band band { m_xResolution, rows, m_yResolution - row - rows, row };
            if (!func(*this, reverseDisplayListIndex(i), band))
                return false;
        }
        return true;
    }

    bool setResolution(const std::size_t x, const std::size_t y)
    {
        if (x == 0 || x > RenderConfig::MAX_DISPLAY_WIDTH || (x & 1) || y == 0 || y > RenderConfig::MAX_DISPLAY_HEIGHT)
            return false;
        const std::size_t rows = RenderConfig::FRAMEBUFFER_SIZE_IN_PIXEL / x;
        m_xResolution = x;
        m_yResolution = y;
        m_rowsPerBand = rows;
        m_displayLines = RenderConfig::getDisplayLines(x, y);
        return true;
    }

""")
replace("    std::size_t m_yLineResolution { 128 };\n    std::size_t m_xResolution { 640 };", """    std::size_t m_xResolution { RenderConfig::MAX_DISPLAY_WIDTH };
    std::size_t m_yResolution { RenderConfig::MAX_DISPLAY_HEIGHT };
    std::size_t m_rowsPerBand { RenderConfig::FRAMEBUFFER_SIZE_IN_PIXEL / RenderConfig::MAX_DISPLAY_WIDTH };""")
path.write_text(source)

load("renderer/threadedvertextransformer/ThreadedVertexTransformer.hpp")
replace("#include <spdlog/spdlog.h>", "#include <spdlog/spdlog.h>\n#include <stdexcept>\n#include <string>")
replace("    using DisplayListDoubleBufferType", "    using Band = DisplayListDispatcherType::Band;\n    using DisplayListDoubleBufferType")
replace("""                    const std::size_t i,
                    const std::size_t,
                    const std::size_t,
                    const std::size_t)""", """                    const std::size_t i,
                    const Band&)""")
section("    template <typename Factory>\n    bool addLastCommandWithFactory", "    template <typename Factory>\n    bool addCommandWithFactory(", "")
replace("[](std::size_t, std::size_t, std::size_t, std::size_t)", "[](const Band&)")
replace("""        const auto factory = [&triangleCmd](DisplayListDispatcherType& dispatcher, const std::size_t i, const std::size_t, const std::size_t, const std::size_t resY)
        {
            const std::size_t currentScreenPositionStart = i * resY;
            const std::size_t currentScreenPositionEnd = currentScreenPositionStart + resY;""", """        const auto factory = [&triangleCmd](DisplayListDispatcherType& dispatcher, const std::size_t i, const Band& band)
        {
            const std::size_t currentScreenPositionStart = band.yStart;
            const std::size_t currentScreenPositionEnd = band.yStart + band.rows;""")
replace("""                return dispatcher.addCommand(i, triangleCmd.getIncremented(currentScreenPositionStart, currentScreenPositionEnd));""",
        """                if (!dispatcher.addCommand(i, triangleCmd.getIncremented(currentScreenPositionStart, currentScreenPositionEnd)))
                    throw std::runtime_error("RasterIX IF band " + std::to_string(i)
                        + " display list exceeded its buffer at " + std::to_string(dispatcher.getDisplayListSize(i)) + " bytes");""")
for plane in ("Color", "Depth", "Stencil"):
    replace(f"""            [this](const std::size_t i, const std::size_t lines, const std::size_t resX, const std::size_t resY)
            {{
                const uint32_t screenSize = static_cast<uint32_t>(resY) * resX * 2;
                const uint32_t addr = m_{plane.lower()}BufferAddr + (screenSize * (lines - i - 1));
                return WriteRegisterCmd {{ {plane}BufferAddrReg {{ addr }} }};
            }});""", f"""            [this](const Band& band)
            {{
                const uint32_t addr = m_{plane.lower()}BufferAddr + band.byteOffset();
                return WriteRegisterCmd {{ {plane}BufferAddrReg {{ addr }} }};
            }});""")
section("            addLastCommand(WriteRegisterCmd { ColorBufferAddrReg", "        addLineColorBufferAddresses();", """            return addLastCommand(WriteRegisterCmd { ColorBufferAddrReg { m_colorBufferAddr } })
                && addLastCommand(cmd);
        }

""")
cmd = "                [&cmd](const std::size_t, const std::size_t, const std::size_t resX, const std::size_t resY)"
for flag in ("enableMemset", "commitFramebuffer", "loadFramebuffer"):
    operation = f"                    c.{flag}();"
    last = source.index(operation) + len(operation)
    first = source.rindex(cmd, 0, last)
    old = source[first:last]
    replace(old, old.replace(cmd, "                [&cmd](const Band& band)").replace(
        "                    const std::size_t screenSize = resX * resY;\n", "").replace("screenSize", "band.pixels()"))
section("                [this](const std::size_t i, const std::size_t, const std::size_t, const std::size_t resY)", "        // Commit", """                [this](const Band& band)
                {
                    return !m_scissorEnabled
                        || (static_cast<int32_t>(band.yStart + band.rows) > m_scissorYStart
                            && static_cast<int32_t>(band.yStart) < m_scissorYEnd);
                });
        }
""")
replace("        m_rasterizer.enableTmu(1, reg.getEnableTmu(1));", """        if constexpr (RenderConfig::TMU_COUNT == 2)
            m_rasterizer.enableTmu(1, reg.getEnableTmu(1));""")
replace("""        reg.setY(m_displayListBuffer.getBack().getYLineResolution());
        return writeReg(reg);""", """        return addCommandWithFactory([reg](const Band& band)
            {
                auto bandResolution = reg;
                bandResolution.setY(band.rows);
                return WriteRegisterCmd { bandResolution };
            });""")
replace("""            [](const std::size_t i, const std::size_t, const std::size_t, const std::size_t resY)
            {
                const uint16_t yOffset = i * resY;
                return WriteRegisterCmd { YOffsetReg { 0, yOffset } };
            });""", """            [](const Band& band)
            {
                return WriteRegisterCmd { YOffsetReg { 0, static_cast<uint16_t>(band.yStart) } };
            });""")
replace('            SPDLOG_CRITICAL("Intermediate upload called, but display list is not single list. This might cause the renderer to crash ...");',
        '            throw std::runtime_error("RasterIX IF band display list exceeded its buffer");')
path.write_text(source)
