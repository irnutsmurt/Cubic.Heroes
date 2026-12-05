// Native PPFX (docs/NATIVE_R3.md, docs/NATIVE_R3B.md): what the recorder
// (ppfx_recorder.cpp, the game's thread), the bridge (ppfx_bridge.cpp, the
// FIFO walker's thread) and the native renderer (ppfx_render.cpp, a thread of
// its own) share.
//
// A record is one PPFX operation -- a draw or a clear -- with an explicit
// description of everything it uses: its colour target, viewport and
// scissor, both programs by content with their parameters, the vertex
// program's constants, its vertex inputs and their bytes, the textures and
// samplers its fragment program reads, and the render state. Each item is
// what a call's arguments said (CellGcmSurface, CellGcmTexture, a
// cellGcmSetTextureAddress's wrap modes, ...), kept in libgcm's own vocabulary
// (its CELL_GCM_* constants and structure fields); none of it is a register
// word. State PPFX's draws use but PPFX did not set comes from whoever set it
// on the same thread: the game's own libgcm calls, or asp's state API
// (docs/NATIVE_R3B.md section 1).
//
// Records go through one bounded queue, in the order PPFX made them:
//   put    the recorder has published records [0, put)
//   walked the walker has reached each of [0, walked) in its own stream
//          (matched it, decided and recorded its handoffs) -- or found it
//          missing
//   done   the native renderer has submitted [0, done); a slot is free again
// The temporary bridge between the records and the FIFO path (the walker's
// matching, the handoffs) is ppfx_bridge.cpp alone; with every graphics
// producer native it goes, and the queue's `walked` with it.
//
// R4 (docs/NATIVE_R4.md, DOTHEROES_PPFX_BYPASS): the libgcm calls whose work
// the records carry do not run for PPFX -- no command of theirs reaches the
// stream, the engine draws none of PPFX's draws -- and the native renderer's
// output is what the rest of the frame sees. A bypassed record reaches the
// walker by a stream marker the recorder writes where its commands would
// have been; the bridge hands the native output back to the engine's
// surface before the engine next reads or writes it (a handback).
#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdint.h>
#include <string>
#include <vector>

namespace ppfx {

// ---- the explicit state -------------------------------------------------------

// Who set an item last: PPFX, the game's own libgcm calls, asp's state API,
// or nobody (the GPU's reset state).
enum By : uint8_t { kByReset = 0, kByPpfx = 1, kByGame = 2, kByAsp = 3 };

struct Surface {            // cellGcmSetSurface: its CellGcmSurface
    uint8_t type, antialias, color_format, color_target, depth_format, depth_location;
    uint8_t color_location[4];
    uint32_t color_offset[4], color_pitch[4], depth_offset, depth_pitch;
    uint16_t width, height, x, y;
};
struct Viewport {           // cellGcmSetViewport
    uint16_t x, y, w, h;
    float zmin, zmax, scale[4], offset[4];
};
struct Scissor { uint16_t x, y, w, h; };   // cellGcmSetScissor
struct Texture {            // cellGcmSetTexture: its CellGcmTexture
    uint8_t format, mipmap, dimension, cubemap, location;
    uint32_t remap;         // the component crossbar, as CellGcmTexture.remap gives it
    uint16_t width, height, depth;
    uint32_t pitch, offset;
};
struct Sampler {
    // cellGcmSetTextureControl
    uint8_t enable, max_aniso; uint16_t min_lod, max_lod;          // lod: 4.8 fixed point
    // cellGcmSetTextureFilter
    uint8_t min_filter, mag_filter, conv; uint16_t bias;           // bias: 13-bit fixed point
    uint8_t filter_signed;                                         // the signed components (none by this API)
    // cellGcmSetTextureAddress
    uint8_t wrap_s, wrap_t, wrap_r, unsigned_remap, zfunc, gamma;
    uint32_t border;        // cellGcmSetTextureBorderColor (ARGB)
    uint8_t address_by;     // By
};
struct VertexInput {        // cellGcmSetVertexDataArray
    uint8_t size, type, stride, location;
    uint16_t frequency;
    uint32_t offset;
};
struct FragmentProgram {    // the bind (CgBinaryProgram, offset, location) and its shader control
    uint32_t offset; uint8_t location;
    uint32_t input_mask;    // CgBinaryFragmentProgram.attributeInputMask
    uint16_t tex_mask, tex_2d, tex_centroid;   // texCoordsInputMask, texCoords2D, texCoordsCentroid
    uint8_t reg_count, depth_replace, output_from_h0, pixel_kill, txp;
    uint8_t gamma;          // cellGcmSetFragmentProgramGammaEnable: the shader packer's sRGB output
};
struct VertexProgram {      // cellGcmSetVertexProgram: its CgBinaryVertexProgram
    uint16_t start;         // instructionSlot
    uint32_t input_mask;    // attributeInputMask
    uint8_t regs_le32;      // registerCount <= 32
};
struct Raster {             // the render state, as the calls gave it
    uint32_t color_mask;    // cellGcmSetColorMask's CELL_GCM_COLOR_MASK_{B,G,R,A} bits
    uint8_t color_mask_by;  // By
    uint8_t blend, alpha_test, depth_test, depth_write, stencil_test, cull, logic_op, dither;
    uint8_t poly_offset_fill, line_smooth, poly_smooth, poly_stipple, line_stipple, two_side_light;
    uint16_t cull_face, front_face, depth_func, shade_model, front_poly_mode, back_poly_mode;
    float poly_offset_factor, poly_offset_units;
    uint8_t aa_enable, alpha_to_coverage, alpha_to_one; uint16_t sample_mask;
    // occlusion queries (cellGcmSetZpassPixelCountEnable, cellGcmSetClearReport,
    // cellGcmSetReport, cellGcmSetRenderEnable): not rendering state, kept for
    // R4's accounting of PPFX's side effects
    uint8_t zpass_count, render_enable_mode;
    // R5: what asp's draws set besides (PPFX turns these off: blend, the
    // alpha and stencil tests). The libgcm constants (CELL_GCM_*), as the
    // calls' arguments give them.
    uint16_t blend_sf_rgb, blend_df_rgb, blend_sf_a, blend_df_a, blend_eq_rgb, blend_eq_a;   // cellGcmSetBlendFunc / Equation
    uint16_t alpha_func; uint8_t alpha_ref;                    // cellGcmSetAlphaFunc
    uint16_t stencil_func, stencil_fail, stencil_zfail, stencil_zpass;   // cellGcmSetStencilFunc / Op
    uint8_t stencil_ref, stencil_func_mask, stencil_write_mask;
    // R7: the game's frame-start reset (func_00029618), whose calls write no
    // words any more: what they set, in their own encoding. The native
    // renderer draws with one colour target, no depth bounds test, one-sided
    // stencil and no point sprites; a draw made with any of these other than
    // that is counted (render report: r7 state the native renderer does not model)
    uint32_t color_mask_mrt;        // 0x0370: cellGcmSetColorMaskMrt
    uint32_t zminmax;               // 0x1D78: cellGcmSetZMinMaxControl (cullNearFar | zclamp << 4 | cullIgnoreW << 8)
    uint8_t blend_mrt;              // 0x036C: cellGcmSetBlendEnableMrt (mrt1 | mrt2 << 1 | mrt3 << 2)
    uint8_t depth_bounds;           // 0x0380: cellGcmSetDepthBoundsTestEnable
    uint8_t two_sided_stencil;      // 0x0348: cellGcmSetTwoSidedStencilTestEnable
    uint8_t point_sprite;           // 0x1EE4/0x1EE8: cellGcmSetPointSpriteControl's enable
    uint32_t point_sprite_ctl;      // ... and its 0x1EE8 word
    uint16_t line_width;            // R7: cellGcmSetLineWidth (0x03B8, 6.3 fixed point; 8 = 1.0) -- the editor's grid
    // beta.7 (issue #20): the blend colour, as the RSX receives it -- cellGcmSetBlendColor's two words (0x031C, 0x037C),
    // or asp's blend setter's colour encoded as it encodes it. Read by the target's format at the draw (blend_constants):
    // an 8-bit target takes the first word as ARGB8; a 16-bit float target takes two half floats from each word,
    // red (low) and green (high), then blue (low) and alpha (high). The reset value is 0.
    uint32_t blend_color, blend_color2;
};
struct VertexData {
    uint32_t base_offset, base_index;   // cellGcmSetVertexDataBase
    uint16_t divider_op;                // cellGcmSetFrequencyDividerOperation
    float current[16][4];               // a disabled input's value (never set by PPFX: the reset (0,0,0,1))
};

// Everything a record draws with. Copied whole into each record.
struct State {
    Surface surface;
    Viewport viewport;
    Scissor scissor;
    FragmentProgram fp;
    VertexProgram vp;
    Texture tex[16];
    Sampler samp[16];
    VertexInput vin[16];
    VertexData vdata;
    Raster raster;
    uint32_t clear_color;   // cellGcmSetClearColor (ARGB)
    uint32_t clear_depth;   // cellGcmSetClearDepthStencil
};
void reset_state(State* s);   // the GPU's reset state

enum { kVpWords = 544 * 4 };

// Immutable bytes known by their content: a program.
struct Blob {
    uint64_t hash;
    std::vector<uint8_t> bytes;
};
using BlobP = std::shared_ptr<const Blob>;
uint64_t program_hash(const uint8_t* p, size_t n);   // Blob::hash of these bytes (M9.2c)
uint64_t fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull);

// ---- records ---------------------------------------------------------------

// kAspDraw (R5, docs/NATIVE_R4.md section 10): one of asp's draws, described from
// asp's own methods; checked against the engine's state at that draw, not rendered yet
// kFlip (R6, docs/NATIVE_R6.md): the game's cellGcmSetFlip -- the frame's end;
// with the native present (DOTHEROES_R6_PRESENT=1) the native renderer
// presents the display buffer it names
// kReport (R6, DOTHEROES_R6_OCCLUSION=1): an occlusion report's operation --
// cellGcmSetClearReport, cellGcmSetReport, cellGcmSetTransferReportData --
// carried out by the native renderer with the counts its own queries took
// R7 (docs/NATIVE_R7.md, DOTHEROES_R7=1): what the walker did for the
// title's synchronisation, now records the native renderer carries out in
// their order --
// kLabel: a label written (cellGcmSetWriteCommandLabel: when consumed; the
//   back-end and texture-read labels: when the work before it has completed)
// kRef: cellGcmSetReferenceCommand -- the ref register written when the work
//   before it has completed (cellGcmFinish waits on it)
// kWait: cellGcmSetWaitLabel -- the consumer waits until the label holds the value
// kTransfer: a 2D copy between surfaces (cellGcmSetTransferImage and its family)
enum Kind : uint32_t { kDraw = 1, kClear = 2, kAspDraw = 3, kFlip = 4, kReport = 5, kLabel = 6, kRef = 7, kWait = 8,
                       kTransfer = 9 };
enum ReportOp : uint32_t { kRepClear = 1, kRepReport = 2, kRepTransfer = 3 };

// A guest surface a record reads (a texture unit) or writes (its colour
// target), as the recorder saw it.
struct Need {
    uint32_t location, offset;     // RSX_LOCATION_*, offset
    uint32_t w, h, pitch;          // the extent the record uses
    uint32_t format;               // texture: the format byte; target: the surface colour format
    uint8_t unit;                  // 0..15 a texture unit, 0xFF the colour target, 0xFE the depth target (R5)
    uint8_t ppfx_wrote;            // an earlier record wrote this address (the native side has it)
                                   // (asp's records: also set for DXT textures, which the walker did not take)
    uint8_t drawn;                 // R7: an earlier record drew or copied into this address -- a native
                                   // image, not guest bytes (the capture check's test; DXT stays guest bytes)
};
enum { kMaxNeeds = 17 };

// A snapshot of guest bytes a draw's vertex arrays read.
struct VtxRange { uint32_t location, offset, bytes, at; };

// What the walker decided for a record, read by the native renderer once
// `walked` has passed it. Slots are the native renderer's (slot_* below):
// the walker copies the engine's surfaces into them in the engine's own
// command stream, and one semaphore, signalled by the engine's submission of
// those copies, orders the native renderer's use after them.
struct Walk {
    uint8_t matched;               // 1 the walker reached it; 0 it never did (counted)
    int16_t hand[kMaxNeeds];       // per need: the slot holding the engine's copy (handoff), or -1
    int16_t ref;                   // the engine's output of this record (a buffer slot, comparison), or -1
    uint32_t ref_w, ref_h;         // its extent
    int16_t sem;                   // the semaphore slot to wait on, or -1
    int64_t ordinal;               // that signal's place in the engine's signal order
    uint8_t want_cmp;              // the comparison asked for this record's output ...
    uint8_t cmp_why;               // ... why (kCmp*), and whether the engine's copy was made
    // R4: native semaphores the engine waited on for handbacks, free again
    // once this record's batch (which waits for an engine signal after those
    // waits) has completed; -1 none
    int16_t release_sem[4];
    // dev cross-check: state items that differ from the engine's at the matched draw
    uint32_t diff_regs, diff_consts, diff_vp, diff_fp, diff_vtx;
};
enum CmpWhy : uint8_t { kCmpNone = 0, kCmpFinal = 1, kCmpEvery = 2, kCmpChange = 3 };

struct Rec {
    uint64_t seq;                  // monotonic: the record's place in PPFX's order
    uint32_t kind;
    uint32_t frame;                // the game's flips before it
    // Where its commands go: the title's ring lap and the IO of the first
    // command, as the call began -- or, when the call's own reserve wraps the
    // ring, lap + 1 at io_alt (the ring's start). The walker tells which.
    uint32_t lap, io, io_alt;
    uint32_t lap_end, io_end;      // kAspDraw: where its commands ended (its draw's return)
    uint32_t why;                  // 0, or a reason the record is not drawable (kWhy*)
    State st;                      // what it draws with
    uint32_t vconst[512][4];       // the vertex program's constants (whole: vc_full; else see cdelta)
    uint32_t vconst_written[16];   // bit per constant ever set (512 bits)
    // R6 (the game thread's cost): the constants as a delta -- the ranges set
    // since the previous record, as words (start << 16 | count, then count x 4
    // values) -- which the native renderer, the records' one in-order
    // consumer, applies to its own copy. vc_full: vconst holds them all
    // (DOTHEROES_R6_VCONST_FULL=1, and whenever the cross-check reads them).
    uint8_t vc_full;
    std::vector<uint32_t> cdelta;
    BlobP vp;                      // vertex program words from its start slot, through its last instruction
    BlobP fp;                      // fragment program bytes as the GPU will read them at this draw
    // the operation
    uint32_t prim, first, count;   // draw arrays (kAspDraw: count is the index count, or the vertex count)
    // kAspDraw (R5): the draw object's index buffer (its address; 0 none,
    // DRAW_ARRAYS) and index type (2: 16-bit), and its vertex count: the
    // vertices [0, vcount) of each enabled stream, read from guest memory
    // by the native renderer (vr[] give the streams' ranges, no bytes)
    uint32_t idx_ea, idx_type, vcount;
    uint64_t src_hash;             // R5 (DOTHEROES_ASP_RACE_CHECK=1): its vertex and index bytes' hash when the game drew it
    // kAspDraw (R5): asp's clears since its previous draw, done before this
    // draw (each on the surface it was made with): CELL_GCM_CLEAR_* bits,
    // the colour (ARGB8, or four floats for a float target), depth (24-bit) and stencil
    struct AspClear { uint32_t mask, argb, depth, stencil; float rgba[4]; Surface surface; } aclear[32];
    uint32_t naclear;
    uint32_t clear_mask;           // clear
    VtxRange vr[16];
    uint32_t nvr;
    std::vector<uint8_t> vdata;
    Need need[kMaxNeeds];
    uint32_t nneed;
    // a guest-memory texture's bytes as the recorder saw them (per unit,
    // only for units whose address no record wrote): small static textures;
    // tex[k].location is the unit
    VtxRange tex[16];
    uint32_t ntex;
    std::vector<uint8_t> tdata;
    // R7 (issue #2): the textures taken at the game's flush, each copied once per flush and shared by every record of
    // that flush that takes the same bytes (tex[k].at is then kTexShared | an index here); tex_bytes() reads either
    std::vector<std::shared_ptr<const std::vector<uint8_t>>> tshared;
    uint8_t bypassed;              // R4: its call's body did not run; the walker meets it at its marker
    uint8_t game_arrays;           // R6: the game's cellGcmSetDrawArrays (Bink's frames): every guest texture taken at the walker (reset in acquire)
    // kFlip (R6): the flip id and the display buffer it names (local memory)
    uint32_t flip_id, flip_offset, flip_pitch, flip_w, flip_h;
    // kReport (R6): the operation, the report type, index (and count of a
    // transfer), the transfer's destination IO offset
    uint32_t rep_op, rep_type, rep_index, rep_count, rep_io;
    uint32_t rep_loc;              // R7: the report area (0 local, 1 main: cellGcmSetReportLocation's)
    // R7: kLabel (index, value, stage 0 consumed / 1 completed), kRef (value),
    // kWait (index, value)
    uint32_t lab_index, lab_value; uint8_t lab_stage;
    // R7: kTransfer -- source and destination (location, offset, pitch, x, y),
    // the extent, bytes per pixel
    uint32_t xs_loc, xs_off, xs_pitch, xs_x, xs_y, xd_loc, xd_off, xd_pitch, xd_x, xd_y, x_w, x_h, x_bpp;
    // R7: the record's guest inputs are taken by the native renderer when it
    // consumes the record (after the flush that would have submitted it), not
    // at the call: vr[] and tex[] give the ranges, their bytes are filled then
    uint8_t deferred;
    // R7's capture check (DOTHEROES_R7_CAPTURE_CHECK=1): the hash of each guest
    // input range (r7_input_hashes) at the game's flush, compared with the
    // bytes when the native renderer takes them
    std::vector<uint64_t> fhash;
    uint8_t fh;
    // R7: its small uncompressed textures were taken at the flush, on the
    // game's thread (tex[], tdata): the game rewrites one of them -- the
    // water's -- inside the window, so later would be too late (section 2)
    uint8_t tex_at_flush;
    Walk walk;
};

enum : uint32_t { kTexShared = 0x80000000u };
// a texture snapshot's bytes in its record (tdata) or in a copy shared at the flush (tshared)
inline const uint8_t* tex_bytes(const Rec* r, const VtxRange& t)
{
    return (t.at & kTexShared) ? r->tshared[t.at & ~kTexShared]->data() : r->tdata.data() + t.at;
}

enum Why : uint32_t {
    kWhyNone = 0,
    kWhyNoVp = 1, kWhyNoFp = 2, kWhyVertex = 3, kWhyUnsupported = 4,
};

// ---- the queue -------------------------------------------------------------

struct Queue {
    enum { kCap = 4096 };   // R5: asp's records too (about 250 a river frame)
    Rec* slot[kCap];
    std::atomic<uint64_t> put{0}, walked{0}, done{0};
    // R7: the records whose commands the game has flushed -- the native
    // renderer consumes [0, flushed) (no walker, no `walked`)
    std::atomic<uint64_t> flushed{0};
    // R7: the records [0, tex_taken) had their small textures taken at a flush (r7_publish); a record published
    // later and marked flushed another way -- the exit drain -- had not, whatever its tex_at_flush says
    std::atomic<uint64_t> tex_taken{0};
    // R6's native present: flips recorded (kFlip published) and presented by
    // the native renderer; a flip completes for the game only once both agree
    std::atomic<uint64_t> flips_recorded{0}, flips_presented{0};
    std::mutex m;
    std::condition_variable cv;    // any of the three moved
    // backpressure: how often and how long the producer waited for room
    std::atomic<uint64_t> full_waits{0}, full_wait_us{0};
    Rec* at(uint64_t i) { return slot[i % kCap]; }
};
Queue& queue();
// a record's small textures were taken at the game's flush (in its tdata/tshared): planned at publish and the flush
// done for it
inline bool tex_taken_at_flush(const Rec* r, const Queue& q)
{
    return r->tex_at_flush && r->seq < q.tex_taken.load(std::memory_order_acquire);
}

// Which parts run (DOTHEROES_PPFX_NATIVE): 0 off; 1 records, the walker's
// match and cross-check (no native rendering: "check"); 2 everything.
int mode();

// The bridge, on the walker's thread (ppfx_bridge.cpp): installed by the
// recorder's start-up when the mode asks for it.
void bridge_install();
void bridge_report(std::vector<std::string>& out);   // the cross-check's aggregate
void render_report(std::vector<std::string>& out);   // comparisons per chain variant
// A frame in which the cross-check found a PPFX draw using state that
// differs from the engine's (the walker's thread): its comparisons'
// differences are counted apart from the others.
void frame_flag_inherited(uint32_t frame);
// The native renderer's start (ppfx_render.cpp), mode 2.
void render_start();
// The native renderer's end: everything recorded is submitted and every
// comparison asked for has run (or is counted as unfinished). At exit.
void render_drain(uint32_t timeout_ms);

// The native renderer's resources the bridge copies into (walker thread).
// Each returns a slot index (or -1: none to be had) and the Vulkan handle; a
// slot is the native renderer's again once its work with it has completed.
bool render_ready();
int slot_image(uint32_t vkformat, uint32_t w, uint32_t h, uint64_t* image);
// A buffer for the engine's output; `prio` 0 sampled, 1 a structure-change
// frame's, 2 a final composite: the higher may use the reserves.
int slot_buffer(uint64_t bytes, uint64_t* buffer, int prio);
int slot_semaphore(uint64_t* semaphore);
void slot_release_semaphore(int slot);   // taken but not used
void slot_release_image(int slot);
void slot_release_buffer(int slot);
// Which records' outputs the walker copies for comparison (kCmp*, or 0).
int compare_wanted(const Rec* r);

// R4's handback (walker thread): the native renderer finishes everything
// walked, puts the native image of the surface at (location, offset) in a
// layout the engine copies from, and submits that with a semaphore to
// signal. Blocks until submitted (or timeout_ms). check: the image is also
// read back in the same batch (*check_rows: its rows once that batch is
// done, *check_slot: give it back with handback_check_done). 0 when done.
struct HandOut {
    uint64_t image;        // VkImage
    uint32_t layout;       // VkImageLayout it is in
    uint32_t w, h, vkformat, bpp;
    int sem_slot;          // the semaphore the native submission signals (a slot)
    uint64_t sem;          // VkSemaphore
    const uint8_t* check_rows;
    int check_slot;
};
int handback_take(uint32_t location, uint32_t offset, bool check, uint32_t timeout_ms, HandOut* out);
void handback_check_done(int check_slot);
// R6: the native image of the colour surface at (location, offset) read back
// into `rows` (its own format: *vkformat, *bpp, *w x *h, rows packed) once
// the native renderer has recorded every record before `upto`. Blocks (any
// thread but the native renderer's) until done or timeout_ms. 0 when done.
int readback_take(uint32_t location, uint32_t offset, uint64_t upto, uint32_t timeout_ms, std::vector<uint8_t>& rows,
                  uint32_t* w, uint32_t* h, uint32_t* vkformat, uint32_t* bpp);
// rsx_be_format the engine keeps a cellGcmSetSurface colour format in
uint32_t surface_beformat(uint32_t color_format);
// R6/R7: a guest read of a display buffer's memory (the snapshot's JPEG and
// PNG encoders) served from the native image; installed with
// cellGcm_set_guest_read_hook. 1 when done.
int guest_read_native(uint32_t loc, uint32_t off, uint32_t pitch, uint32_t w, uint32_t h);
// M11.2f: the rendering resolution asked for -- w x h (the game's 16:9 frame at the largest size inside it), 0 x 0
// the output's own size (the window's drawable, the display's in fullscreen); it takes effect between two frames,
// within the device's limits and memory. _now: the frame's size drawn now, and why it is lower than asked
// (0 not, 1 the device's image limits, 2 its memory).
void render_resolution(uint32_t w, uint32_t h);
// M11.2g: the game's button prompts in the player's style (port/prompts.cpp). A texture's prompt identity from its
// first level (bc: 1-3 for BC1-BC3; 0: not one of the game's prompt textures), the style and bindings now as one number
// (a texture drawn for another is made again), and its first level as the player sees it (RGBA, each further level
// made from it; false: the texture as it is).
uint64_t prompt_texture_id(uint32_t bc, uint32_t w, uint32_t h, const uint8_t* level0, size_t bytes);
uint64_t prompt_sig();
bool prompt_texture_patch(uint64_t id, uint32_t bc, uint32_t w, uint32_t h, uint32_t nlv, const uint8_t* level0,
                          std::vector<std::vector<uint8_t>>& levels);
void render_resolution_now(uint32_t* w, uint32_t* h, int* why);
extern std::atomic<uint64_t> s_guest_reads, s_guest_read_fail;
// R4's stream marker (ppfx_bridge.cpp, the producer's thread): written into
// the command buffer of the context at ctx_ea where a bypassed record's
// commands would have gone. false when it could not be written (counted).
bool bridge_marker(uint32_t ctx_ea, uint64_t seq);
// The VkFormat the engine keeps a colour surface of this cellGcmSetSurface
// colour format in (the engine's eng_surface_format, the backend's table).
uint32_t surface_vkformat(uint32_t color_format, uint32_t* bpp);
// The VkFormat of an rsx_be_format (the backend's table), 0 when none.
uint32_t be_vkformat_pub(uint32_t be_format, uint32_t* bpp);

// Counters every part adds to, reported every 10 s and at exit
// (DOTHEROES_PPFX_REPORT, default ppfx_report.txt).
struct Stats {
    std::atomic<uint64_t> calls{0}, ppfx_calls{0}, nested_ppfx{0}, foreign_state_calls{0}, other_thread_calls{0};
    std::atomic<uint64_t> unmodelled{0};          // PPFX calls with commands the recorder has no encoder for
    std::atomic<uint64_t> local_copies{0};        // the game's copies into local memory seen
    // R8 (docs/NATIVE_R8.md section 8.4): of those and of the inline transfers, the ones made on
    // another thread than the producer's -- what the recorder's lock is there for
    std::atomic<uint64_t> local_copies_other{0}, transfers_other{0};
    // R8 (section 8.4, step 1): copies and transfers other threads handed over, written into the
    // shadow by the producer (0 in play; with DOTHEROES_RECORDER_HANDOFF_TEST=1 its own too)
    std::atomic<uint64_t> shadow_handoffs{0};
    std::atomic<uint64_t> asp_calls{0}, asp_restores{0}, asp_store_mismatch{0};   // asp's state API seen
    std::atomic<uint64_t> transfers{0}, reports{0};   // PPFX's report copies and report requests (side effects)
    std::atomic<uint64_t> draws{0}, clears{0}, depth_clears{0}, frames{0};
    std::atomic<uint64_t> producer_threads{0};    // > 1: the single-producer assumption broke
    std::atomic<uint64_t> flushes_for_room{0};    // the ring's put moved forward for a full queue (R5)
    std::atomic<uint64_t> exit_signal_skips{0};   // at exit, batches not waiting for an engine that stopped
    std::atomic<uint64_t> wraps_in_call{0};       // records the walker found at their wrapped position
    std::atomic<uint64_t> ends_at_ring_end{0};    // records whose commands ended at the ring's end
    std::atomic<uint64_t> rec_ns{0};              // the recorder's own time on the game's thread
    std::atomic<uint64_t> rec_exit_ns{0};         // R6: of the draws' records built at their return (sampled)
    std::atomic<uint64_t> matched{0}, missed{0}, foreign_draws{0}, foreign_clears{0};
    std::atomic<uint64_t> lap_delta_changes{0};
    std::atomic<uint64_t> xc_draws{0}, xc_regs{0}, xc_consts{0}, xc_vp{0}, xc_fp{0}, xc_vtx{0}, xc_tex{0};
    std::atomic<uint64_t> handoffs{0}, handoff_fail{0};
    std::atomic<uint64_t> handoffs_shared{0};   // R5: handoffs not needed: asp drew the surface natively
    // the native renderer
    std::atomic<uint64_t> n_draws{0}, n_clears{0}, n_skipped{0}, n_unsupported{0}, n_batches{0};
    std::atomic<uint64_t> n_pipelines{0}, n_images{0}, n_image_bytes{0}, n_static_textures{0}, n_feedback{0};
    // M9.0: what the pipelines' first uses cost (ppfx_render.cpp compile_account; docs/SHADER_PREPARATION.md
    // requirement 5): the programs to text, the text to SPIR-V (glslang or the cache), the driver's pipeline
    std::atomic<uint64_t> pipe_text_ns{0}, pipe_spirv_ns{0}, pipe_driver_ns{0}, pipe_max_ns{0};
    std::atomic<uint64_t> n_spirv_glslang{0}, n_spirv_cached{0}, n_pipe_over_4ms{0}, n_pipe_over_16ms{0};
    // M9.2d (docs/M92_SHADER_PLAN.md): pipelines built in play that the preparation had made (from its cache) or
    // had not (compiled now); the frames that held building
    std::atomic<uint64_t> n_pipe_prepared{0}, n_pipe_unforeseen{0}, pipe_prepared_ns{0}, pipe_unforeseen_ns{0};
    std::atomic<uint64_t> n_build_frames{0}, build_frame_max_ns{0}, build_frame_max_build_ns{0};
    std::atomic<uint64_t> n_pipe_warm{0};   // M9.2d: pipelines a draw took from the warm-up, made before it
    std::atomic<uint64_t> n_frames{0};    // frames with PPFX records (the per-frame figures' denominator)
    std::atomic<uint64_t> n_asp_draws{0}, n_asp_vertex_bytes{0}, n_asp_clears{0}, n_asp_lines{0};   // R5: asp's records drawn natively
    std::atomic<uint64_t> asp_race_checked{0}, asp_race_changed{0};   // R5: guest bytes changed between the record and its native draw
    std::atomic<uint64_t> n_retired{0};   // images replaced at an address (another size or format) and destroyed later
    std::atomic<uint64_t> n_barriers{0}, n_barriers_full{0}, n_handoff_copies{0}, n_snapshot_copies{0};
    std::atomic<uint64_t> n_area_copies{0};   // beta.7 (#19): area-filtered copies of scaled targets made
    std::atomic<uint64_t> n_dof_skipped{0}, n_dof_mixed{0};   // beta.7 (#18): composites skipped (0%), mixed
    std::atomic<uint64_t> n_present_scaled{0};   // beta.7 G3: frames scaled to the output by our pass
    std::atomic<uint64_t> n_aniso_units{0};      // beta.7 G5: texture units bound with the player's anisotropy
    // draws whose fragment program reads a texture unit the game has disabled (the placeholder's
    // value, ppfx_render.cpp), and those units
    std::atomic<uint64_t> n_disabled_unit_draws{0}, disabled_units{0};
    // comparisons: wanted = asked for; then exactly one of equal, differ,
    // skipped_* (never compared, and why) or unfinished (in flight at the end)
    std::atomic<uint64_t> cmp_wanted{0}, cmp_records{0}, cmp_equal{0}, cmp_differ{0};
    std::atomic<uint64_t> cmp_skip_no_ref{0}, cmp_skip_no_readback{0}, cmp_skip_extent{0}, cmp_skip_not_drawn{0};
    std::atomic<uint64_t> cmp_unfinished{0};
    std::atomic<uint64_t> cmp_change_wanted{0}, cmp_change_done{0};   // of them, structure-change frames'
    std::atomic<uint64_t> cmp_differ_inherited{0};   // differences in frames the cross-check flagged
    std::atomic<uint64_t> cmp_finals{0}, cmp_finals_equal{0}, cmp_triggers{0}, cmp_queue_waits{0}, cmp_queue_wait_ns{0};
    // the walker waiting for a comparison's readback buffer (a final's or a
    // change frame's), and with DOTHEROES_PPFX_COMPARE_NOWAIT=1 the ones skipped instead
    std::atomic<uint64_t> cmp_slot_waits{0}, cmp_slot_wait_ns{0}, cmp_slot_skips{0};
    std::atomic<uint64_t> hand_no_slot{0}, hand_copy_fail{0}, hand_slot_waits{0}, hand_slot_wait_ns{0};
    // textures taken from guest memory by the walker, at the record's place in the stream
    std::atomic<uint64_t> guest_tex{0}, guest_tex_bytes{0}, guest_tex_fail{0};
    std::atomic<uint64_t> wait_walker_us{0}, wait_signal_us{0}, gpu_ns{0}, cpu_record_ns{0}, compare_ns{0};
    std::atomic<uint64_t> gpu_draw_ns{0}, gpu_copy_ns{0}, gpu_readback_ns{0}, gpu_other_ns{0};   // the batches' timestamps, by section
    std::atomic<uint64_t> bridge_ns{0}, xcheck_ns{0};   // the walker's thread: the bridge's callbacks, the cross-check in them
    // R4: the bypass (the recorder), the markers and handbacks (the bridge)
    std::atomic<uint64_t> r4_frames{0}, r4_records{0}, r4_skipped{0}, r4_kept{0}, r4_exit_mismatch{0};
    std::atomic<uint64_t> markers_written{0}, marker_wraps{0}, marker_fail{0};
    std::atomic<uint64_t> markers_met{0}, marker_unknown{0}, marker_r3_matched{0}, matched_r3_in_r4{0};
    std::atomic<uint64_t> handbacks{0}, handback_fail{0}, handback_ns{0}, handback_wait_ns{0};
    std::atomic<uint64_t> handbacks_by_kind[6];   // 0 a draw's target, 1 texture, 2 transfer/guest, 3 present, 4 clear, 5 other
    std::atomic<uint64_t> hb_checked{0}, hb_equal{0}, hb_differ{0};
    std::atomic<uint64_t> present_hashes{0};
    // R5: asp's records
    std::atomic<uint64_t> asp_records{0}, asp_matched{0}, asp_missed{0}, asp_xc_draws{0}, asp_xc_differ{0};
    std::atomic<uint64_t> asp_draw_events{0};   // engine draw events inside a matched asp draw's commands
    std::atomic<uint64_t> asp_group_restores{0};   // asp's state items restored from its store by a re-emission
    std::atomic<uint64_t> game_draw_records{0};    // the game's own indexed draws recorded with asp's (R5)
    std::atomic<uint64_t> asp_tex_snapshots{0};    // small textures taken as the game drew (R5)
    std::atomic<uint64_t> asp_bypassed{0}, asp_bypassed_words{0}, asp_not_bypassed{0}, asp_marker_fail{0};   // R5's bypass
    std::atomic<uint64_t> asp_state_bypassed{0}, asp_state_words{0}, asp_state_kept{0};   // R5's bypass, stage 2
    // R6: the game's own producers (DOTHEROES_R6_PRODUCERS=1): its clears and
    // draw-arrays draws recorded, the calls whose bodies did not run, and the
    // clears narrower than their surface (the native clear takes it whole)
    std::atomic<uint64_t> r6_game_clears{0}, r6_game_arrays{0}, r6_game_skipped{0}, r6_clears_scissored{0};
    std::atomic<uint64_t> r6_game_arrays_walked{0}, r6_flip_clears{0}, clears_masked{0};   // R6: Bink's records' textures taken at the walker; clears done at a flip; PPFX colour clears of some channels only
    std::atomic<uint64_t> fclr_depth{0}, fclr_shown{0}, fclr_other{0};   // R6: the clears done at a flip, by kind
    // R6's native present: frames presented, flips with no native image of their display buffer
    std::atomic<uint64_t> r6_presents{0}, r6_present_missing{0}, r6_present_ns{0};
    std::atomic<uint64_t> r6_takeback{0}, r6_takeback_words{0};   // asp's clears and pass starts taken back
    // R6's skipped bodies (DOTHEROES_R6_SKIP=1): asp's draws and the game's
    // indexed draws replaced at their entry (the body never runs), the calls
    // left to their bodies and why; =verify: the body runs and the
    // replacement's predicted effects are compared with what it did
    std::atomic<uint64_t> skip_asp_draws{0}, skip_game_draws{0}, skip_fallback_args{0}, skip_fallback_ctx{0};
    std::atomic<uint64_t> skip_fallback_set{0}, skip_cache_hits{0}, skip_no_draw{0};
    std::atomic<uint64_t> skip_extra_sets{0}, skip_count_override{0};   // draws with more stream sets, a vertex-count override
    std::atomic<uint64_t> skv_draws{0}, skv_binds_equal{0}, skv_binds_differ{0}, skv_counter_bad{0}, skv_cache_bad{0};
    std::atomic<uint64_t> skv_r3_bad{0}, skv_stream_words_bad{0};
    // ... asp's program functions (vertex upload, constants, fragment upload,
    // patch, pair bind) replaced at entry; the heap's first set-up left to its
    // body; verify: the fields the replacement would write against the body's
    std::atomic<uint64_t> skip_prog{0}, skip_prog_heap{0}, skpv_calls{0}, skpv_fields_bad{0}, skpv_r3_bad{0};
    // ... and (=all) asp's state functions: setters, clears, passes, targets,
    // samplers, textures, the shadow map; the calls left to their bodies (not
    // on the title's context)
    std::atomic<uint64_t> skip_state{0}, skip_state_left{0}, skip_restores{0};
    // verify: the state the replacement records against the R5 path's after
    // the body (State compared whole, then by part), its guest stores and r3
    std::atomic<uint64_t> sksv_calls{0}, sksv_state_equal{0}, sksv_state_differ{0}, sksv_stores_bad{0}, sksv_r3_bad{0};
    std::atomic<uint64_t> sksv_differ_by[8];
    // R6's occlusion reports: the operations recorded, the counted draws and
    // queries the native renderer made, the reports and transfers it wrote,
    // render enables in the conditional mode (never seen), other report types
    std::atomic<uint64_t> occ_ops{0}, occ_draws{0}, occ_reports{0}, occ_transfers{0}, occ_cond_render{0};
    std::atomic<uint64_t> occ_other_types{0}, occ_writebacks{0}, occ_sum_last{0}, occ_missing{0};
    // R6 (=all): cellGcmSetVertexProgram's default constants applied with its
    // body skipped (matrices among them), and its verify (DOTHEROES_R6_VP_VERIFY=1
    // with the body run: the prediction against the nested parameter calls)
    std::atomic<uint64_t> vpd_sets{0}, vpd_matrices{0}, vpd_programs{0};
    std::atomic<uint64_t> vpdv_programs{0}, vpdv_equal{0}, vpdv_differ{0}, vpdv_count_differ{0}, vpdv_game{0}, vp_new_cases{0};
    // R7 (no walker): the game's flushes (records published to the native
    // renderer), flushes forced by a full queue; command words found in the
    // title's ring at a flush (written by a function no hook replaces) and the
    // flushes with any; the remaining writers' calls replaced; the label,
    // reference and wait records; the transfers; the reset's state
    std::atomic<uint64_t> r7_flushes{0}, r7_forced{0}, r7_words{0}, r7_word_flushes{0};
    std::atomic<uint64_t> r7_markers{0}, r7_jumps{0}, r7_reset_calls{0}, r7_reset_nondefault{0}, r7_reportloc{0};
    std::atomic<uint64_t> r7_labels{0}, r7_labels_done{0}, r7_refs{0}, r7_refs_done{0}, r7_waits{0}, r7_wait_spins{0}, r7_wait_timeouts{0};
    std::atomic<uint64_t> r7_wait_us{0}, r7_reports{0}, r7_legacy_reports{0}, r7_legacy_transfers_dropped{0};
    std::atomic<uint64_t> r7_xfer_calls{0}, r7_xfers{0}, r7_xfer_unsupported{0}, r7_unknown_calls{0};
    std::atomic<uint64_t> r7_deferred{0}, r7_deferred_bytes{0}, r7_unmodelled_draws{0}, r7_flip_executed{0};
    std::atomic<uint64_t> cc_records{0}, cc_ranges{0}, cc_bytes{0}, cc_changed_records{0}, cc_changed_ranges{0};
    std::atomic<uint64_t> r7_heap_setups{0}, r7_invalidates{0}, r7_line_width_calls{0}, r7_wide_line_draws{0};
    std::atomic<uint64_t> r7_flush_tex{0}, r7_flush_tex_bytes{0}, cc_flush_taken_changed{0};
};
Stats& stats();
void passtime_report(FILE* f);   // beta.7 G0 (ppfx_render.cpp)
void census_report(FILE* f);     // beta.7 G5 (ppfx_render.cpp)
void shadow_report(FILE* f);     // beta.7 G6 (ppfx_render.cpp)
void ao_report(FILE* f);         // beta.7 G6b (ppfx_render.cpp)
void hl_report(FILE* f);         // beta.7 HDR H2 (ppfx_render.cpp)
void report_add(const char* line);   // a line in the next report (diagnostics)
// R7's capture check: a record's guest inputs (vertex ranges, the index
// buffer, the textures no record drew), one hash a range; `what` names each
int r7_capture_check();
void r7_input_hashes(const Rec* r, std::vector<uint64_t>& out, std::vector<std::string>* what,
                     std::vector<uint8_t>* taken_at_flush = nullptr);
// R7: a record's small uncompressed guest textures taken into it at the
// flush (the game's thread): chosen at publish, copied at the flush
void r7_plan_take(Rec* r);   // at publish: which of its small textures the flush takes (issue #2)
void r7_take_at_flush();     // at the game's flush: those textures' bytes into their records

}  // namespace ppfx
