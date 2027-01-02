#pragma once
// Xenos register indices (dword index into the register file; the CPU sees
// register i at guest address 0x7FC80000 + i * 4). Names follow the ATI/AMD
// R400-family convention that Xenia also uses.
#include <cstdint>

namespace acme::gpu::reg
{
    // Command processor
    constexpr uint32_t CP_RB_BASE = 0x01C0;
    constexpr uint32_t CP_RB_CNTL = 0x01C1;
    constexpr uint32_t CP_RB_RPTR_ADDR = 0x01C3;
    constexpr uint32_t CP_RB_RPTR = 0x01C4;
    constexpr uint32_t CP_RB_WPTR = 0x01C5; // the CPU writes here (0x7FC80714) to kick the ring
    constexpr uint32_t SCRATCH_UMSK = 0x01DC;
    constexpr uint32_t SCRATCH_ADDR = 0x01DD;
    constexpr uint32_t SCRATCH_REG0 = 0x0578; // ..0x057F, mirrored to SCRATCH_ADDR when UMSK allows
    constexpr uint32_t RBBM_STATUS = 0x05D0;
    constexpr uint32_t COHER_SIZE_HOST = 0x0A2F;
    constexpr uint32_t COHER_BASE_HOST = 0x0A30;
    constexpr uint32_t COHER_STATUS_HOST = 0x0A31;
    constexpr uint32_t RB_EDRAM_TIMING = 0x0F00;
    constexpr uint32_t RB_BC_CONTROL = 0x0F01;
    constexpr uint32_t D1MODE_V_COUNTER = 0x194C;
    constexpr uint32_t D1MODE_INTERRUPT_STATUS = 0x1951;
    constexpr uint32_t D1MODE_VIEWPORT_SIZE = 0x1961;

    // Render backend surfaces
    constexpr uint32_t RB_SURFACE_INFO = 0x2000;  // pitch 0-13, msaa 16-17
    constexpr uint32_t RB_COLOR_INFO = 0x2001;    // EDRAM base 0-11, format 16-19, exp bias 20-25
    constexpr uint32_t RB_DEPTH_INFO = 0x2002;    // EDRAM base 0-11, format 16 (0 D24S8, 1 D24FS8)
    constexpr uint32_t RB_COLOR1_INFO = 0x2003;
    constexpr uint32_t RB_COLOR2_INFO = 0x2004;
    constexpr uint32_t RB_COLOR3_INFO = 0x2005;
    constexpr uint32_t PA_SC_SCREEN_SCISSOR_TL = 0x200E;
    constexpr uint32_t PA_SC_SCREEN_SCISSOR_BR = 0x200F;
    constexpr uint32_t PA_SC_WINDOW_OFFSET = 0x2080;
    constexpr uint32_t PA_SC_WINDOW_SCISSOR_TL = 0x2081;
    constexpr uint32_t PA_SC_WINDOW_SCISSOR_BR = 0x2082;

    constexpr uint32_t VGT_MAX_VTX_INDX = 0x2100;
    constexpr uint32_t VGT_MIN_VTX_INDX = 0x2101;
    constexpr uint32_t VGT_INDX_OFFSET = 0x2102;
    constexpr uint32_t VGT_MULTI_PRIM_IB_RESET_INDX = 0x2103;
    constexpr uint32_t RB_COLOR_MASK = 0x2104;
    constexpr uint32_t RB_BLEND_RED = 0x2105; // ..ALPHA 0x2108 (floats)
    constexpr uint32_t RB_STENCILREFMASK_BF = 0x210C;
    constexpr uint32_t RB_STENCILREFMASK = 0x210D;
    constexpr uint32_t RB_ALPHA_REF = 0x210E;
    constexpr uint32_t PA_CL_VPORT_XSCALE = 0x210F; // then XOFFSET, YSCALE, YOFFSET, ZSCALE, ZOFFSET
    constexpr uint32_t SQ_PROGRAM_CNTL = 0x2180;
    constexpr uint32_t SQ_CONTEXT_MISC = 0x2181;
    constexpr uint32_t SQ_INTERPOLATOR_CNTL = 0x2182;
    constexpr uint32_t VGT_EVENT_INITIATOR = 0x21F9;
    constexpr uint32_t VGT_DRAW_INITIATOR = 0x21FC;

    constexpr uint32_t RB_DEPTHCONTROL = 0x2200;
    constexpr uint32_t RB_BLENDCONTROL0 = 0x2201;
    constexpr uint32_t RB_COLORCONTROL = 0x2202;
    constexpr uint32_t RB_HIZCONTROL = 0x2203;
    constexpr uint32_t PA_CL_CLIP_CNTL = 0x2204;
    constexpr uint32_t PA_SU_SC_MODE_CNTL = 0x2205;
    constexpr uint32_t PA_CL_VTE_CNTL = 0x2206;
    constexpr uint32_t RB_MODECONTROL = 0x2208;
    constexpr uint32_t RB_BLENDCONTROL1 = 0x2209;
    constexpr uint32_t RB_BLENDCONTROL2 = 0x220A;
    constexpr uint32_t RB_BLENDCONTROL3 = 0x220B;
    constexpr uint32_t PA_SU_POINT_SIZE = 0x2280;
    constexpr uint32_t PA_SU_POINT_MINMAX = 0x2281;
    constexpr uint32_t PA_SU_LINE_CNTL = 0x2282;
    constexpr uint32_t PA_SU_VTX_CNTL = 0x2302;

    constexpr uint32_t RB_COPY_CONTROL = 0x2318;
    constexpr uint32_t RB_COPY_DEST_BASE = 0x2319;
    constexpr uint32_t RB_COPY_DEST_PITCH = 0x231A;
    constexpr uint32_t RB_COPY_DEST_INFO = 0x231B;
    constexpr uint32_t RB_HIZ_CLEAR = 0x231C;
    constexpr uint32_t RB_DEPTH_CLEAR = 0x231D;
    constexpr uint32_t RB_COLOR_CLEAR = 0x231E;
    constexpr uint32_t RB_COLOR_CLEAR_LO = 0x231F;

    // Shader constants
    constexpr uint32_t SHADER_CONSTANT_000_X = 0x4000;  // 512 float4: 0-255 vertex, 256-511 pixel
    constexpr uint32_t SHADER_CONSTANT_256_X = 0x4400;
    constexpr uint32_t SHADER_CONSTANT_FETCH_00_0 = 0x4800; // 32 texture fetch x 6 dwords = 96 vertex fetch x 2
    constexpr uint32_t SHADER_CONSTANT_BOOL_000_031 = 0x4900; // 8 dwords = 256 bools
    constexpr uint32_t SHADER_CONSTANT_LOOP_00 = 0x4908;      // 32 loop constants

    constexpr uint32_t kCount = 0x10000;
}

namespace acme::gpu
{
    // RB_MODECONTROL.edram_mode
    enum class EdramMode : uint32_t { kIgnore = 0, kColorDepth = 4, kDepth = 5, kCopy = 6 };

    enum class PrimitiveType : uint32_t
    {
        kNone = 0x00, kPointList = 0x01, kLineList = 0x02, kLineStrip = 0x03, kTriangleList = 0x04,
        kTriangleFan = 0x05, kTriangleStrip = 0x06, kTriangleWithWFlags = 0x07, kRectangleList = 0x08,
        kLineLoop = 0x0C, kQuadList = 0x0D, kQuadStrip = 0x0E, kPolygon = 0x0F,
    };

    // Type-3 packet opcodes
    namespace pm4
    {
        constexpr uint32_t ME_INIT = 0x48, NOP = 0x10, INDIRECT_BUFFER = 0x3F, INDIRECT_BUFFER_PFD = 0x37,
            WAIT_FOR_IDLE = 0x26, WAIT_REG_MEM = 0x3C, WAIT_REG_EQ = 0x52, WAIT_REG_GTE = 0x53,
            WAIT_UNTIL_READ = 0x5C, WAIT_IB_PFD_COMPLETE = 0x5D, REG_RMW = 0x21, REG_TO_MEM = 0x3E,
            MEM_WRITE = 0x3D, MEM_WRITE_CNTR = 0x4F, COND_EXEC = 0x44, COND_WRITE = 0x45,
            EVENT_WRITE = 0x46, EVENT_WRITE_SHD = 0x58, EVENT_WRITE_CFL = 0x59, EVENT_WRITE_EXT = 0x5A,
            EVENT_WRITE_ZPD = 0x5B, DRAW_INDX = 0x22, DRAW_INDX_2 = 0x36, DRAW_INDX_BIN = 0x34,
            DRAW_INDX_2_BIN = 0x35, VIZ_QUERY = 0x23, SET_STATE = 0x25, SET_CONSTANT = 0x2D,
            SET_CONSTANT2 = 0x55, SET_SHADER_CONSTANTS = 0x56, LOAD_ALU_CONSTANT = 0x2F, IM_LOAD = 0x27,
            IM_LOAD_IMMEDIATE = 0x2B, LOAD_CONSTANT_CONTEXT = 0x2E, INVALIDATE_STATE = 0x3B,
            SET_SHADER_BASES = 0x4A, SET_BIN_BASE_OFFSET = 0x4B, SET_BIN_MASK = 0x50, SET_BIN_SELECT = 0x51,
            CONTEXT_UPDATE = 0x5E, INTERRUPT = 0x54, IM_STORE = 0x2C, SET_BIN_MASK_LO = 0x60,
            SET_BIN_MASK_HI = 0x61, SET_BIN_SELECT_LO = 0x62, SET_BIN_SELECT_HI = 0x63,
            // Not a hardware opcode: the runtime's VdSwap writes it into the ring to present a frame.
            XE_SWAP = 0x64;

        constexpr uint32_t Type0(uint32_t index, uint32_t count) { return ((count - 1) << 16) | index; }
        constexpr uint32_t Type2() { return 0x80000000u; }
        constexpr uint32_t Type3(uint32_t opcode, uint32_t count) { return 0xC0000000u | ((count - 1) << 16) | (opcode << 8); }
        constexpr uint32_t kSwapSignature = 0x53574150; // 'SWAP'
    }
}
