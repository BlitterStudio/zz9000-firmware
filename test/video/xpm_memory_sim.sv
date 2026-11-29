`timescale 1ns / 1ps

/* Test-only behavioural stand-in for xpm_memory_sdpram, for Verilator. It
 * covers the one configuration video_formatter.v's line buffer uses:
 * independent clocks, byte write enables on port A, a narrower port B with
 * read latency 1, no ECC and no reset. The low address bit of the narrow
 * port selects the low half of the wide word, as in the Xilinx primitive.
 * Vivado xsim uses the real macro; this model does not stand in for its
 * collision or power behaviour. */
module xpm_memory_sdpram #(
    parameter integer MEMORY_SIZE = 2048,
    parameter MEMORY_PRIMITIVE = "auto",
    parameter CLOCKING_MODE = "common_clock",
    parameter ECC_MODE = "no_ecc",
    parameter MEMORY_INIT_FILE = "none",
    parameter MEMORY_INIT_PARAM = "0",
    parameter integer USE_MEM_INIT = 1,
    parameter WAKEUP_TIME = "disable_sleep",
    parameter integer AUTO_SLEEP_TIME = 0,
    parameter integer MESSAGE_CONTROL = 0,
    parameter integer USE_EMBEDDED_CONSTRAINT = 0,
    parameter MEMORY_OPTIMIZATION = "true",
    parameter integer WRITE_DATA_WIDTH_A = 32,
    parameter integer BYTE_WRITE_WIDTH_A = 32,
    parameter integer ADDR_WIDTH_A = 6,
    parameter RST_MODE_A = "SYNC",
    parameter integer READ_DATA_WIDTH_B = 32,
    parameter integer ADDR_WIDTH_B = 6,
    parameter READ_RESET_VALUE_B = "0",
    parameter integer READ_LATENCY_B = 2,
    parameter WRITE_MODE_B = "no_change",
    parameter RST_MODE_B = "SYNC"
) (
    input wire sleep,
    input wire clka,
    input wire ena,
    input wire [WRITE_DATA_WIDTH_A/BYTE_WRITE_WIDTH_A-1:0] wea,
    input wire [ADDR_WIDTH_A-1:0] addra,
    input wire [WRITE_DATA_WIDTH_A-1:0] dina,
    input wire injectsbiterra,
    input wire injectdbiterra,
    input wire clkb,
    input wire rstb,
    input wire enb,
    input wire regceb,
    input wire [ADDR_WIDTH_B-1:0] addrb,
    output reg [READ_DATA_WIDTH_B-1:0] doutb = 0,
    output wire sbiterrb,
    output wire dbiterrb
);
    localparam integer RATIO = WRITE_DATA_WIDTH_A / READ_DATA_WIDTH_B;
    localparam integer BYTES = WRITE_DATA_WIDTH_A / BYTE_WRITE_WIDTH_A;

    reg [WRITE_DATA_WIDTH_A-1:0] mem [0:(1 << ADDR_WIDTH_A)-1];
    reg [WRITE_DATA_WIDTH_A-1:0] wide_word;
    integer i, b;

    initial for (i = 0; i < (1 << ADDR_WIDTH_A); i = i + 1) mem[i] = 0;

    assign sbiterrb = 1'b0;
    assign dbiterrb = 1'b0;

    always @(posedge clka) begin
        if (ena) begin
            for (b = 0; b < BYTES; b = b + 1)
                if (wea[b])
                    mem[addra][b * BYTE_WRITE_WIDTH_A +: BYTE_WRITE_WIDTH_A] <=
                        dina[b * BYTE_WRITE_WIDTH_A +: BYTE_WRITE_WIDTH_A];
        end
    end

    always @(posedge clkb) begin
        if (enb) begin
            wide_word = mem[addrb / RATIO];
            doutb <= wide_word >> ((addrb % RATIO) * READ_DATA_WIDTH_B);
        end
    end
endmodule
