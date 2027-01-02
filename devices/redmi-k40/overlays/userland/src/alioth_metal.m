/*
 * The device object of a Metal driver for this port, as a real library.
 *
 * (The K40's, plan M1: hackios-xnu-userland a79ff07's userland/src/redwoodmetal.m -- MIT, Copyright (c) 2026 Darwin
 * on redwood contributors, the licence in tools/mesa/metal/LICENSE.hackios-xnu-userland -- under this port's names:
 * the GPU service HakiosGPU, the compiler library libhakios.air, the classes AliothMetal*. Measurements quoted below
 * are a79ff07's, made on its Adreno 635; this one is an Adreno 650.)
 *
 * What Metal demands of a plugin's device class was measured rather than guessed
 * (docs/metal.md section 10): `MTLAddDevice` (0x181a1875c) wants an object that comes back
 * non-nil from -initWithAcceleratorPort:, conforms to MTLDevice and MTLDeviceSPI -- both
 * asserted, both fatal -- and answers -featureProfile, -maxBufferLength and
 * -supportsVertexAmplificationCount:. Four methods. Everything else in the registration
 * path, including the 64-field limits table and the 42 feature queries, _MTLDevice fills
 * in itself once -featureProfile answers.
 *
 * Three decisions in how this is written, each for a measured reason:
 *
 *   - The class is declared in SOURCE, not built with objc_allocateClassPair as the probes
 *     did. That needs the private class symbol at link time, and it is bindable: IOGPU
 *     itself imports `_OBJC_CLASS_$__MTLDevice` together with its metaclass. Only the name
 *     is declared here -- nothing about Apple's 36 ivars or their offsets, which belong to
 *     Metal 306.6.4 and are nowhere written down. Our own ivars are placed by the runtime
 *     after Apple's, which is what the non-fragile ABI is for.
 *   - `<MTLDeviceSPI>` is declared at RUNTIME, with class_addProtocol. The protocol is
 *     private and requires 337 instance methods; writing that declaration out would mean
 *     copying 337 signatures we do not implement, and the only thing the two assertions in
 *     MTLAddDevice read is conformsToProtocol:. One call says the same thing truthfully.
 *     MTLDeviceSPI adopts MTLDevice, so one declaration satisfies both.
 *   - -initWithAcceleratorPort: opens this port's OWN gpu service, `HakiosGPU`, the way
 *     Mesa's shim does (tools/mesa/hakios-drm/hakios.drm.c: IOServiceOpen with type 0,
 *     then msm-shaped requests through IOConnectCallStructMethod). That is the road the
 *     resource layer will take, and it already carries Mesa's own dispatches today. The
 *     IOGPU road was measured shut: IOServiceOpen on our IOAcceleratorES service with
 *     Apple's type 1 answers kIOReturnUnsupported.
 *
 * The first resource is here too. A Metal buffer on this port is a GEM allocation of the
 * kernel's own gpu driver, made and mapped exactly the way Mesa's shim makes and maps one
 * (tools/mesa/hakios-drm/hakios.drm.c): kMsmGemNew (0x42) for the memory, MSM_INFO_GET_IOVA
 * through kMsmGemInfo (0x43) for the address the GPU sees, IOConnectMapMemory64 for the
 * address the processor sees, kDrmGemClose (0x09) to give it back. The kernel makes that
 * memory write-combined, with no cache of this processor between the program and what the
 * GPU reads, which is also why -didModifyRange: has nothing to do.
 *
 * Metal.framework has no `_MTLBuffer` to inherit -- only `_MTLResource`, a thin base over
 * `_MTLObjectWithLabel` -- so the buffer class is ours, as it is in Apple's own drivers
 * (`IOGPUMetalBuffer`, `AGXA11FamilyBuffer`).
 *
 * The compute path is here too, and it is where subsystem (1) finally carries something.
 * Metal hands a driver one function's LLVM module through -[_MTLFunction bitcodeData], and
 * those bytes were checked against our own AIR reader over all eleven functions of
 * AV1SW.metallib -- same lengths, same checksums (docs/metal.md 10.12). The front end that
 * reads them lives in Mesa, so the compiling and the dispatching are asked of
 * /redwood/lib/libhakios.air.dylib through the contract in tools/mesa/air/air_metal.h.
 *
 * That library is loaded with dlopen rather than linked, for a measured reason: the device
 * object must exist even when there is no GPU. The port starts the Adreno only with the
 * boot argument gpu=1, and a device that refuses to be created at all would take Metal's
 * whole discovery down with it; a device that answers its name and its limits and refuses
 * to make a pipeline is the truthful object in that case.
 *
 * Ordering is Metal's, not Gallium's: an encoder RECORDS its dispatches and the command
 * buffer runs them when it is committed. Dispatching as they are encoded would be less
 * code and would quietly reorder work an application committed in a particular order.
 *
 * Depth and stencil are here, and what that amounts to is four things: a texture of a depth
 * pixel format, an MTLDepthStencilState over the private _MTLDepthStencilState (whose SPI
 * has four methods Apple leaves answering NO, overridden here with the truth about the
 * descriptor), the render pass descriptor's depth and stencil attachments, and the
 * depth-range half of -setViewport:, which is the only thing in Metal that moves this
 * driver's quad in z at all.
 *
 * ARGUMENT BUFFERS are here, and what they are here is a RECORDER: Metal's encoder writes
 * 8-byte handles into a buffer and those are an Apple GPU's descriptors, so this driver
 * records (resource, Metal id) against (destination buffer, destination offset) instead
 * and the draw binds every member the pipeline's shaders declare. The buffer's contents
 * are never read, and an argument buffer the application did not fill through an encoder
 * is refused BY NAME (docs/air.md 8.2, and the MTLArgumentEncoder implementation at the
 * end of this file).
 *
 * BUFFER OFFSETS are honoured, which they were not: Metal's own `offset:` is recorded at
 * the encoder and judged at the draw, where the pipeline says whether an index is a
 * stream, a set or a buffer argument. A `constant` one is served at any offset -- the
 * compiler library uploads the block when the GPU cannot fetch from that offset -- and a
 * `device` one the GPU cannot fetch from is refused by name, because the shader may write
 * it and a copy would lose the writes.
 *
 * What is NOT here, and is not pretended: heaps, events, fences and texture views -- the
 * rest of docs/metal.md 10.8. (The K40, 2026-11-09: blit encoders, the viewport rectangle,
 * [[threadgroup(0)]] memory and multisample resolve came off this list.)
 *
 * Every line this file writes carries the PROCESS it was written by
 * (`aliothmetal[progname pid]:`, see rw_print): a driver is a library, four or five
 * Metal clients are alive in one boot of this port, and a refusal nobody can attribute
 * is half a refusal.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>          /* for MTLSize and the public enumerations, nothing private */
#import <objc/message.h>
#include <pthread.h>                /* (the K40's) alioth_gpu, the one lock of the compiler library */
#import <objc/runtime.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <fcntl.h>

#include "alioth_drawable.h"
#include "pvrtc.h"                  /* (the K40's) PVRTC decoded for an Adreno, as the GL library does */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

/* (2026-12-10, W10 -- the owner: "默认值都丢进去") a switch the phone proved and the owner made a default: on unless
 * the boot-args say NAME=0 (a word of its own) */
static BOOL
bootarg_off(const char *args, const char *name)
{
	size_t n = strlen(name);

	for (const char *at = strstr(args, name); at != NULL; at = strstr(at + 1, name)) {
		if ((at == args || at[-1] == ' ') && at[n] == '=' && at[n + 1] == '0' && (at[n + 2] == '\0' || at[n + 2] == ' '))
			return YES;
	}
	return NO;
}


/* The contract with Mesa's side, copied here rather than included: this file is built by
 * userland/build.sh, which knows nothing of Mesa's tree, and the declarations are few.
 * tools/mesa/air/air_metal.h is the original and explains each call. */
struct rwa_device;
struct rwa_buffer;
struct rwa_texture;
struct rwa_sampler;
struct rwa_query;
struct rwa_compute;
/* (11-21) rwa_texture_write in three (air_metal.h): the map, the copy (no lock needed), the unmap */
struct rwa_texture_upload {
	void *transfer;
	void *map;
	size_t map_stride, map_layer_stride;
	size_t row;
	unsigned format;
	unsigned width, height, depth;
};
struct rwa_compute_info {
	unsigned max_threads_per_group, thread_execution_width, static_shared_bytes;
	unsigned buffers, textures, samplers;
	/* which of those buffer indices are ARGUMENT BUFFERS, one bit each: Metal has one
	 * buffer table and an index in it is either a set or an argument. Appended, so
	 * every field above keeps the offset this file already reads -- and this file and
	 * the library still have to be rebuilt together. */
	unsigned argbuf_mask;
};
struct rwa_texture_shape {
	unsigned pixel_format, type, width, height, depth;
	unsigned array_length, mip_levels, sample_count, usage;
};
struct rwa_sampler_state {
	unsigned address[3];
	unsigned min_filter, mag_filter, mip_filter, compare_function, max_anisotropy;
	unsigned normalized_coordinates;
	float lod_min, lod_max;
};
struct rwa_bindings {
	struct rwa_buffer *const *buffers;
	unsigned buffer_count;
	struct rwa_texture *const *textures;
	unsigned texture_count;
	struct rwa_sampler *const *samplers;
	unsigned sampler_count;
};
/* ARGUMENT BUFFERS. There is no argument buffer to write on this driver: the frontend
 * resolves every member of a set to a binding while translating, and Metal's 8-byte
 * handles are an Apple GPU's descriptors, which a Gallium driver cannot read. So
 * MTLArgumentEncoder RECORDS (resource, Metal id) against (destination buffer,
 * destination offset) and the draw binds what it finds -- air_metal.h carries the whole
 * of why, including why an argument buffer nobody encoded has to be refused by name. */
#define RWA_MAX_ARGBUF_MEMBERS 64
enum rwa_argbuf_kind {
	RWA_ARGBUF_BUFFER = 0,
	RWA_ARGBUF_TEXTURE = 1,
	RWA_ARGBUF_SAMPLER = 2,
};
struct rwa_argbuf_member {
	unsigned id;             /* Metal's [[id(n)]], which the application names */
	unsigned kind;           /* enum rwa_argbuf_kind */
	unsigned index;          /* the flat index the frontend allocated */
	unsigned write;
	char name[48];
};
struct rwa_argbuf_layout {
	unsigned metal_index;    /* the [[buffer(n)]] the set is bound at */
	unsigned encoded_length; /* 8 bytes per member the set declares: Apple's own number */
	unsigned alignment;
	unsigned member_count;
	struct rwa_argbuf_member members[RWA_MAX_ARGBUF_MEMBERS];
};
/* Metal's buffer table for one stage: what is bound at each index AND AT WHAT OFFSET,
 * which `rwa_bindings.buffers` has no room for. One array for both of the things an
 * offset means, because Metal has one -setFragmentBuffer:offset:atIndex: behind both: for
 * an argument buffer it is WHICH ENCODING in that buffer to read, and for a buffer
 * argument it is which block of it the shader's pointer starts at. The library serves a
 * `constant` one at any offset (uploading when the GPU cannot fetch from it) and refuses
 * a `device` one the GPU cannot fetch from, by name -- air_metal.h says why. */
struct rwa_buffer_bind {
	struct rwa_buffer *buffer;   /* what the application bound at this Metal index */
	size_t offset;               /* Metal's own `offset:` */
};
struct rwa_render;
struct rwa_depth_stencil;
/* MTLVertexDescriptor's two arrays, indexed by Metal's own indices: attributes[n] by the
 * shader's [[attribute(n)]] and layouts[k] by the buffer index an attribute names. A
 * format of MTLVertexFormatInvalid (0) is "not configured", which is what a fresh
 * MTLVertexDescriptor holds everywhere, so a zeroed shape carries no layout at all. */
#define RWA_MAX_VERTEX_ATTRIBUTES 31
#define RWA_MAX_VERTEX_BUFFERS    31
struct rwa_vertex_attribute {
	unsigned format, offset, buffer_index;
};
struct rwa_vertex_layout {
	unsigned stride, step_function, step_rate;
};
/* MTLRenderPipelineColorAttachmentDescriptor's blend half, per colour attachment, as
 * Metal's own numbers: the library maps MTLBlendFactor, MTLBlendOperation and
 * MTLColorWriteMask by table and refuses what it cannot serve by name. `write_mask` is
 * MTLColorWriteMask, whose bits run the OTHER WAY from Gallium's colormask (Metal's Red is
 * 1 << 3) -- which is the library's business and not this driver's: this passes the number
 * Metal gave it and reverses nothing. */
struct rwa_color_blend {
	unsigned blending_enabled;
	unsigned rgb_blend_operation, alpha_blend_operation;
	unsigned source_rgb_blend_factor, destination_rgb_blend_factor;
	unsigned source_alpha_blend_factor, destination_alpha_blend_factor;
	unsigned write_mask;
};
struct rwa_render_shape {
	unsigned color_format[8];
	unsigned color_count;
	unsigned depth_format;
	unsigned stencil_format;
	unsigned sample_count;
	struct rwa_vertex_attribute vertex_attribute[RWA_MAX_VERTEX_ATTRIBUTES];
	struct rwa_vertex_layout vertex_layout[RWA_MAX_VERTEX_BUFFERS];
	/* APPENDED, 260 bytes at the END: every field above keeps the offset this driver
	 * already writes. A field inserted in the MIDDLE of a struct shared with the library
	 * has cost this port twice -- a primitive type that arrived as 1871292816, and
	 * struct air_resource growing by eight bytes so that every resource after the first
	 * was read eight bytes early. `color_blend_count` of 0 means this shape carries NO
	 * blend state, which is blending off and all four channels written; a zeroed entry
	 * cannot stand in for that, because MTLColorWriteMaskNone is 0 and Metal's default
	 * writeMask is All. */
	struct rwa_color_blend color_blend[8];
	unsigned color_blend_count;
};
struct rwa_render_info {
	unsigned vertex_buffers, fragment_buffers, fragment_textures, fragment_samplers;
	unsigned generated_vertex_stage;
	unsigned fragment_writes_depth;
	/* what the vertex descriptor became: how many elements were built, the Metal
	 * attribute index of each (in driver_location order, which is the shader's and not
	 * Metal's), how many stream slots a draw must cover and which of them are fetched
	 * from. The mask is what splits Metal's one buffer table at the draw. */
	unsigned vertex_attribute_count;
	unsigned vertex_attribute_index[16];
	unsigned vertex_streams;
	unsigned vertex_stream_mask;
	/* and which buffer indices of each stage are argument buffers. Metal's one table per
	 * stage now holds three things -- a vertex stream, a buffer argument and a set --
	 * and only the shader and the vertex descriptor together say which an index is. */
	unsigned vertex_argbuf_mask;
	unsigned fragment_argbuf_mask;
	/* and what the blend state became: one bit per attachment that ends up blending, and
	 * four bits per attachment of colour write mask in GALLIUM's order (R 0x1 .. A 0x8),
	 * which is MTLColorWriteMask's reversed. Printed rather than trusted: for any mask
	 * but All, None, green|blue and red|alpha these four bits MUST differ from the
	 * writeMask this driver passed, so a log line where they agree is a log line saying
	 * the bits were never reversed. Filled in BY the library, so this struct must not be
	 * shorter than the library's. */
	unsigned blend_enabled_mask;
	unsigned color_write_masks;
};
struct rwa_vertex_stream {
	struct rwa_buffer *buffer;
	size_t offset;
};
struct rwa_stencil_face {
	unsigned compare_function;
	unsigned stencil_fail_operation;
	unsigned depth_fail_operation;
	unsigned depth_stencil_pass_operation;
	unsigned read_mask, write_mask;
};
struct rwa_depth_stencil_state {
	unsigned depth_compare_function;
	unsigned depth_write_enabled;
	struct rwa_stencil_face front, back;
};
struct rwa_draw {
	struct rwa_texture *const *color;
	unsigned color_count;
	const float *clear_color;
	struct rwa_texture *depth;
	const float *clear_depth;
	const unsigned *clear_stencil;
	const struct rwa_depth_stencil *depth_stencil;
	unsigned stencil_reference[2];
	const float *depth_range;
	struct rwa_bindings vertex;
	struct rwa_bindings fragment;
	unsigned primitive;
	unsigned vertex_start, vertex_count;
	/* the indexed forms: -drawIndexedPrimitives: and its instanced ones. Appended, as
	 * air_metal.h says, so that every field above keeps the offset this driver already
	 * reads -- but the library and this file still have to be rebuilt together, and
	 * `vertex_count` is the INDEX count for an indexed draw (there is deliberately no
	 * second count field for the two to disagree in). */
	struct rwa_buffer *index_buffer;
	unsigned index_type;
	size_t index_buffer_offset;
	int base_vertex;
	unsigned instance_count;
	unsigned base_instance;
	/* the vertex streams: -setVertexBuffer:offset:atIndex:, indexed by that index, and
	 * a second array beside `vertex.buffers` because a stream carries an OFFSET and is
	 * checked against the layout rather than against the shader's [[buffer(n)]]. Both
	 * come off the one table Metal has, and the pipeline's vertex_stream_mask says
	 * which index belongs to which side. */
	const struct rwa_vertex_stream *vertex_streams;
	unsigned vertex_stream_count;
	/* Metal's buffer table for each stage: the offsets `vertex.buffers` and
	 * `fragment.buffers` have nowhere to put -- an argument buffer's encoding offset
	 * and a buffer argument's own offset alike. APPENDED rather than put inside
	 * rwa_bindings, which is embedded by value above: a field added there would move
	 * `primitive` and every index field after it, which is how a primitive type once
	 * arrived as 1871292816. */
	const struct rwa_buffer_bind *vertex_buffer_table;
	unsigned vertex_buffer_table_count;
	const struct rwa_buffer_bind *fragment_buffer_table;
	unsigned fragment_buffer_table_count;
	/* (the K40's) MTLViewport's rectangle, { originX, originY, width, height }; NULL is the whole attachment.
	 * Appended, as the tables were. */
	const float *viewport;
	/* (the K40's) the rasterizer state: MTLCullMode, CounterClockwise as 1, MTLScissorRect or NULL, Lines as 1 */
	unsigned cull_mode;
	unsigned front_ccw;
	const unsigned *scissor;
	unsigned fill_lines;
	/* (the K40's) 1: not waited for, the framebuffer kept -- a command buffer's draws batched into one pass */
	unsigned keep_bound;
	/* (the K40's) the blend colour (NULL: zero) and the depth bias { bias, slope, clamp } (NULL: none) */
	const float *blend_color;
	const float *depth_bias;
	/* (the K40's) an indirect draw's arguments for the GPU to read (only when rwa_draw_features() says so) */
	struct rwa_buffer *indirect_buffer;
	size_t indirect_offset;
	/* (the K40's, 11-16) each colour attachment's own clear: 4 floats per attachment and bit i = attachment i
	 * cleared (RWA_DRAW_CLEAR_EACH; NULL: clear_color for all); MTLDepthClipModeClamp as 1 (RWA_DRAW_DEPTH_CLAMP) */
	const float *clear_colors;
	unsigned clear_color_mask;
	unsigned depth_clamp;
	/* (the K40's, 11-16) colour attachments that are the one-sample resolve texture, rendered at tile_samples and
	 * resolved in the GPU's tiles (RWA_DRAW_TILE_RESOLVE) */
	unsigned tile_resolve_mask;
	unsigned tile_samples;
	/* (2026-12-12, S2.1) the pass descriptor's renderTargetWidth / Height, 0: none (RWA_DRAW_RENDER_SIZE; the library
	 * reads them only with HAKIOS_METAL_MIXED_SIZES=1, metal_mixed_sizes=1) */
	unsigned render_width;
	unsigned render_height;
};
/* (the K40's) Metal's pipeline reflection, air_metal.h's rwa_argument (rwa_render_arguments) */
struct rwa_struct_member {
	const char *name;
	const char *type_name;
	unsigned offset, size;
	unsigned is_struct;
};
struct rwa_argument {
	unsigned kind;                    /* MTLArgumentType's own numbers */
	unsigned index;
	unsigned active;
	unsigned access;                  /* MTLArgumentAccess */
	unsigned size, align;
	unsigned array_length;
	unsigned texture_type;
	unsigned type_known;
	unsigned element, element_bits;   /* 1 float, 2 int, 3 uint (enum rwa_element) */
	unsigned is_depth;
	const char *name;
	const char *type_name;
	unsigned member_count;
	const struct rwa_struct_member *members;
};
/* (2026-12-14, S2.5) a stage's function constants for rwa_render_create_fc / rwa_compute_create_fc (air_metal.h):
 * the ones the caller set, each its index and its value as the bits of its type; `refused` comes back 1 when the
 * library could not translate the stage with them */
struct rwa_constant {
	unsigned index;
	uint64_t bits;
};
struct rwa_stage_constants {
	const struct rwa_constant *values;
	unsigned count;
	unsigned refused;
};

/*
 * The library's MTLVertexFormat table, checked against Apple's own header HERE, where the
 * SDK is in hand: tools/mesa/air/air_metal.c carries those numbers as literals (it has no
 * Metal headers to read them from), this file is compiled against
 * iPhoneOS16.5.sdk/System/Library/Frameworks/Metal.framework/Headers/MTLVertexDescriptor.h,
 * and a disagreement between the two would be a vertex fetched in the wrong format rather
 * than anything that fails. So it is a build failure of this driver instead.
 *
 * Nothing in this file switches on these names; they are asserted and otherwise the
 * numbers pass through as the application gave them, exactly as MTLPixelFormat does.
 */
_Static_assert((int)MTLVertexFormatInvalid == 0 && (int)MTLVertexFormatUChar2 == 1 &&
		   (int)MTLVertexFormatChar2 == 4 &&
		   (int)MTLVertexFormatUChar2Normalized == 7 &&
		   (int)MTLVertexFormatChar2Normalized == 10,
	       "MTLVertexFormat's 8-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatUShort2 == 13 && (int)MTLVertexFormatShort2 == 16 &&
		   (int)MTLVertexFormatUShort2Normalized == 19 &&
		   (int)MTLVertexFormatShort2Normalized == 22 &&
		   (int)MTLVertexFormatHalf2 == 25,
	       "MTLVertexFormat's 16-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatFloat == 28 && (int)MTLVertexFormatFloat4 == 31 &&
		   (int)MTLVertexFormatInt == 32 && (int)MTLVertexFormatUInt == 36 &&
		   (int)MTLVertexFormatInt1010102Normalized == 40 &&
		   (int)MTLVertexFormatUInt1010102Normalized == 41 &&
		   (int)MTLVertexFormatUChar4Normalized_BGRA == 42,
	       "MTLVertexFormat's 32-bit forms are not where air_metal.c's table has them");
_Static_assert((int)MTLVertexFormatUChar == 45 && (int)MTLVertexFormatChar == 46 &&
		   (int)MTLVertexFormatUCharNormalized == 47 &&
		   (int)MTLVertexFormatCharNormalized == 48 &&
		   (int)MTLVertexFormatUShort == 49 && (int)MTLVertexFormatShort == 50 &&
		   (int)MTLVertexFormatUShortNormalized == 51 &&
		   (int)MTLVertexFormatShortNormalized == 52 &&
		   (int)MTLVertexFormatHalf == 53,
	       "MTLVertexFormat's one-component forms are not where air_metal.c's table "
	       "has them");
_Static_assert((int)MTLVertexStepFunctionConstant == 0 &&
		   (int)MTLVertexStepFunctionPerVertex == 1 &&
		   (int)MTLVertexStepFunctionPerInstance == 2 &&
		   (int)MTLVertexStepFunctionPerPatch == 3 &&
		   (int)MTLVertexStepFunctionPerPatchControlPoint == 4,
	       "MTLVertexStepFunction is not what air_metal.c's refusals name");

/*
 * THE BLEND ENUMERATIONS, asserted for the same reason and with more riding on it: the
 * compiler library maps all three BY TABLE, and if Apple's numbering were not what those
 * tables assume the result would be a composite with the wrong arithmetic in it rather
 * than anything that fails. MTLBlendFactor and pipe_blendfactor agree on only two of
 * nineteen values, so there is no cast to fall back on and no accident that would be
 * harmless.
 *
 * This is one of the two independent sources for the numbering, and it is the one that
 * can be made into a BUILD FAILURE: the SDK header compiled against here is
 * iPhoneOS16.5.sdk's own MTLRenderPipeline.h, the release this driver runs on.
 *
 * MTLColorWriteMask is the one to look at twice. Its bits run from Alpha at 1 << 0 up to
 * Red at 1 << 3, which is the OPPOSITE ORDER from Gallium's colormask, where red is 0x1.
 * Four of the sixteen masks are palindromes and survive the confusion -- None, All,
 * green|blue and red|alpha -- so a driver that got this backwards would still pass any
 * test built out of "write everything" and "write nothing".
 */
_Static_assert((int)MTLBlendFactorZero == 0 && (int)MTLBlendFactorOne == 1 &&
		   (int)MTLBlendFactorSourceColor == 2 &&
		   (int)MTLBlendFactorOneMinusSourceColor == 3 &&
		   (int)MTLBlendFactorSourceAlpha == 4 &&
		   (int)MTLBlendFactorOneMinusSourceAlpha == 5 &&
		   (int)MTLBlendFactorDestinationColor == 6 &&
		   (int)MTLBlendFactorOneMinusDestinationColor == 7 &&
		   (int)MTLBlendFactorDestinationAlpha == 8 &&
		   (int)MTLBlendFactorOneMinusDestinationAlpha == 9 &&
		   (int)MTLBlendFactorSourceAlphaSaturated == 10,
	       "MTLBlendFactor's served values are not where air_metal.c's table has them");
_Static_assert((int)MTLBlendFactorBlendColor == 11 &&
		   (int)MTLBlendFactorOneMinusBlendColor == 12 &&
		   (int)MTLBlendFactorBlendAlpha == 13 &&
		   (int)MTLBlendFactorOneMinusBlendAlpha == 14 &&
		   (int)MTLBlendFactorSource1Color == 15 &&
		   (int)MTLBlendFactorOneMinusSource1Color == 16 &&
		   (int)MTLBlendFactorSource1Alpha == 17 &&
		   (int)MTLBlendFactorOneMinusSource1Alpha == 18,
	       "MTLBlendFactor's refused values are not where air_metal.c's refusals name "
	       "them, so a refusal would name the wrong factor");
_Static_assert((int)MTLBlendOperationAdd == 0 && (int)MTLBlendOperationSubtract == 1 &&
		   (int)MTLBlendOperationReverseSubtract == 2 &&
		   (int)MTLBlendOperationMin == 3 && (int)MTLBlendOperationMax == 4,
	       "MTLBlendOperation is not the identity air_metal.c's table states it is");
_Static_assert((int)MTLColorWriteMaskNone == 0 && (int)MTLColorWriteMaskAlpha == 1 &&
		   (int)MTLColorWriteMaskBlue == 2 && (int)MTLColorWriteMaskGreen == 4 &&
		   (int)MTLColorWriteMaskRed == 8 && (int)MTLColorWriteMaskAll == 0xf,
	       "MTLColorWriteMask's bits are not the reverse of Gallium's colormask, which "
	       "is what air_metal.c's table is");

/*
 * AND THE SHAPE OF THE TWO STRUCTS THIS FILE TYPES OUT BY HAND, which is the bug this
 * port has paid for twice: a primitive type that arrived as 1871292816, and struct
 * air_resource growing by eight bytes so that every resource after the first was read
 * eight bytes early.
 *
 * The numbers below are the same numbers asserted in tools/mesa/air/air_metal.c against
 * the library's own definitions. Neither file can see the other's structs, so this is
 * not a comparison -- it is two independent statements of one agreement, and an edit to
 * one side alone fails to build on that side. The offsets are asserted as well as the
 * sizes, because the whole discipline here is that a new field goes on the END: a field
 * inserted in the middle keeps the size and moves everything after it, which is exactly
 * the failure that is invisible.
 */
_Static_assert(sizeof(struct rwa_color_blend) == 32 &&
		   sizeof(struct rwa_render_shape) == 1052 &&
		   offsetof(struct rwa_render_shape, vertex_attribute) == 48 &&
		   offsetof(struct rwa_render_shape, vertex_layout) == 420 &&
		   offsetof(struct rwa_render_shape, color_blend) == 792 &&
		   offsetof(struct rwa_render_shape, color_blend_count) == 1048,
	       "struct rwa_render_shape here is not the shape air_metal.c asserts: a field "
	       "was added in the middle, or only one of the two copies was rebuilt");
_Static_assert(sizeof(struct rwa_render_info) == 116 &&
		   offsetof(struct rwa_render_info, vertex_argbuf_mask) == 100 &&
		   offsetof(struct rwa_render_info, blend_enabled_mask) == 108,
	       "struct rwa_render_info here is not the shape air_metal.c asserts, and this "
	       "one the LIBRARY writes into: too short is a buffer overrun");

/*
 * WHOSE SENTENCE THIS IS. Every line this driver writes goes through here, and the reason
 * is an attribution that could not be made: a boot's log held
 *
 *     aliothmetal: fragment buffer 2 at offset 1164: ...
 *     aliothmetal: no drawable: pixel format 500 is not one ...
 *
 * one after the other, and four or five Metal clients were alive in that boot (backboardd,
 * SpringBoard, chronod and this port's own application). The drawable refusal was pinned on
 * backboardd only by reading QuartzCore's own os_log line beside it, which is a guess, and
 * the offset refusals could not be attributed at all. A driver is a library: its lines are
 * written by somebody else's process, and the process is the first thing a reader needs.
 *
 * So the prefix is `aliothmetal[progname pid]:`, built once per process -- getprogname()
 * is the name launchd or the shell gave it, which is what the log's other lines carry too.
 *
 * It flushes, for the reason RW_ONCE below flushes: stdio to a console is block-buffered,
 * the processes that reach these sites are the ones that then abort, and a line written and
 * not flushed dies with the process. One flush per sentence costs nothing next to the draw
 * that provoked it.
 */
static void rw_print(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* and the one method this driver installs into Metal's own function class, whose reason
 * is a measurement and is written where it is done (the end of this file) */
static void ensure_function_encoder(void);

/*
 * (The K40: in an application -- the device registered by the application itself, plan M1 step 1 -- stdout goes
 * nowhere; the sentence goes to the console as well, where the kernel's log keeps it, in one write.)
 */
static void
rw_print(const char *fmt, ...)
{
	static char who[96];
	static int console = -2;
	char line[1024];
	int n;
	va_list ap;

	if (who[0] == '\0') {
		snprintf(who, sizeof(who), "aliothmetal[%s %d]", getprogname(), getpid());
	}
	if (console == -2) {
		console = open("/dev/console", O_WRONLY | O_NOCTTY);
	}
	n = snprintf(line, sizeof(line), "%s: ", who);
	va_start(ap, fmt);
	vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	va_end(ap);
	fputs(line, stdout);
	fflush(stdout);
	if (console >= 0) {
		(void)write(console, line, strlen(line));
	}
}


/* Diagnostic only. Site numbers are stable IDs taken from the allocation
 * lines in 309a57f5. Leave runtime-owned allocations and ObjC objects alone. */
#include "metal_heap.h"
#include <malloc/malloc.h>
static __typeof__(&malloc_zone_check) alioth_heap_zone;

static int
alioth_check_zone(void)
{
	return alioth_heap_zone(NULL);
}

static void
alioth_heap_setup(void)
{
	char args[4096] = {0};
	size_t len = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0 || !hm_selected(args, getprogname()))
		return;
	/* Full process checks are expensive. Only at explicit snapshots and
	 * only if requested and exported by this phone's allocator. */
	const char key[] = "metal_heap_zone=1";
	const char *z = strstr(args, key);
	if (z && (z == args || z[-1] == ' ') && (!z[sizeof(key)-1] || z[sizeof(key)-1] == ' ')) {
		alioth_heap_zone = (__typeof__(alioth_heap_zone))dlsym(RTLD_DEFAULT, "malloc_zone_check");
		if (!alioth_heap_zone)
			rw_print("heap: zone check unavailable\n");
	}
	hm_start(alioth_heap_zone ? alioth_check_zone : NULL);
}

static struct {
	void *handle;
	struct rwa_device *(*device_open)(char *, size_t);
	void (*device_close)(struct rwa_device *);
	const char *(*device_name)(struct rwa_device *);
	struct rwa_buffer *(*buffer_create)(struct rwa_device *, size_t, char *, size_t);
	void *(*buffer_map)(struct rwa_buffer *);
	size_t (*buffer_size)(struct rwa_buffer *);
	void (*buffer_destroy)(struct rwa_buffer *);
	struct rwa_compute *(*compute_create)(struct rwa_device *, const void *, size_t,
					      const char *, struct rwa_compute_info *, char *,
					      size_t);
	void (*compute_destroy)(struct rwa_compute *);
	struct rwa_texture *(*texture_create)(struct rwa_device *,
					      const struct rwa_texture_shape *, char *, size_t);
	/* (the K40's, 11-17) a memoryless multisample depth/stencil texture: one sample of memory, its samples in the
	 * tiles (air_metal.h); screen calls only, as texture_create */
	struct rwa_texture *(*texture_create_tile_only)(struct rwa_device *, const struct rwa_texture_shape *, char *,
							size_t);
	int (*texture_write)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			     const unsigned[3], const void *, size_t, char *, size_t);
	/* (11-21) the same in three, for the copy outside the lock (boot-arg metal_upload=1); NULL in an older library */
	int (*texture_write_begin)(struct rwa_texture *, unsigned, unsigned, const unsigned[3], const unsigned[3], size_t,
				   struct rwa_texture_upload *, char *, size_t);
	void (*texture_write_copy)(const struct rwa_texture_upload *, const void *);
	void (*texture_write_end)(struct rwa_texture *, struct rwa_texture_upload *);
	int (*texture_read)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			    const unsigned[3], void *, size_t, char *, size_t);
	int (*depth_read)(struct rwa_texture *, unsigned, unsigned, const unsigned[3],
			  const unsigned[3], float *, uint8_t *, char *, size_t);
	void (*texture_destroy)(struct rwa_texture *);
	struct rwa_sampler *(*sampler_create)(struct rwa_device *,
					      const struct rwa_sampler_state *, char *, size_t);
	void (*sampler_destroy)(struct rwa_sampler *);
	int (*dispatch)(struct rwa_compute *, const struct rwa_bindings *,
			const unsigned[3], const unsigned[3], char *, size_t);
	int (*dispatch_buffers)(struct rwa_compute *, const struct rwa_bindings *,
				const struct rwa_buffer_bind *, unsigned, const unsigned[3],
				const unsigned[3], char *, size_t);
	/* (the K40's, 11-17) a piece of a grid that does not divide into its threadgroups (air_metal.h) */
	int (*dispatch_base)(struct rwa_compute *, const struct rwa_bindings *, const struct rwa_buffer_bind *,
			     unsigned, const unsigned[3], const unsigned[3], const unsigned[3], char *, size_t);
	int (*compute_grid_split_ok)(const struct rwa_compute *);
	/* (11-17) and with the whole grid, for a kernel that reads its shape (air_metal.h rwa_dispatch_grid) */
	int (*dispatch_grid)(struct rwa_compute *, const struct rwa_bindings *, const struct rwa_buffer_bind *,
			     unsigned, const unsigned[3], const unsigned[3], const unsigned[3], const unsigned[3],
			     const unsigned[3], char *, size_t);
	int (*module_argbufs)(struct rwa_device *, const void *, size_t, const char *,
			      struct rwa_argbuf_layout *, unsigned, unsigned *, char *,
			      size_t);
	int (*argbuf_encode_buffer)(struct rwa_buffer *, size_t, unsigned,
				    struct rwa_buffer *, size_t, char *, size_t);
	int (*argbuf_encode_texture)(struct rwa_buffer *, size_t, unsigned,
				     struct rwa_texture *, char *, size_t);
	int (*argbuf_encode_sampler)(struct rwa_buffer *, size_t, unsigned,
				     struct rwa_sampler *, char *, size_t);
	unsigned (*argbuf_encoded_members)(const struct rwa_buffer *, size_t);
	struct rwa_render *(*render_create)(struct rwa_device *, const void *, size_t,
					    const char *, const void *, size_t, const char *,
					    const struct rwa_render_shape *,
					    struct rwa_render_info *, char *, size_t);
	void (*render_destroy)(struct rwa_render *);
	int (*render_draw)(struct rwa_render *, const struct rwa_draw *, char *, size_t);
	/* (the K40's: a pass that clears and draws nothing, -[AliothMetalRenderEncoder endEncoding]) */
	int (*render_clear)(struct rwa_device *, struct rwa_texture *const *, unsigned, const float *,
			    struct rwa_texture *, const float *, const unsigned *, char *, size_t);
	struct rwa_texture *(*split_zs_begin)(struct rwa_texture *, struct rwa_texture *, unsigned, char *, size_t);
	int (*split_zs_finish)(struct rwa_texture *, struct rwa_texture *, struct rwa_texture *, unsigned,
	    struct rwa_texture *, struct rwa_texture *, char *, size_t);
	struct rwa_depth_stencil *(*depth_stencil_create)(struct rwa_device *,
							  const struct rwa_depth_stencil_state *,
							  char *, size_t);
	void (*depth_stencil_destroy)(struct rwa_depth_stencil *);
	int (*finish)(struct rwa_device *, char *, size_t);
	/* (the K40's) a kernel's [[threadgroup(0)]] size for its next dispatch; looked up, not required */
	int (*compute_threadgroup_bytes)(struct rwa_compute *, unsigned, char *, size_t);
	/* (11-18) ... and any [[threadgroup(n)]]'s, n < 8; looked up, not required */
	int (*compute_threadgroup_bytes_at)(struct rwa_compute *, unsigned, unsigned, char *, size_t);
	/* (the K40's) a multisample attachment resolved by the GPU; looked up, not required */
	int (*texture_resolve)(struct rwa_device *, struct rwa_texture *, struct rwa_texture *, char *, size_t);
	/* (the K40's) pipeline reflection, by stage; looked up, not required */
	int (*render_arguments)(struct rwa_render *, unsigned, struct rwa_argument *, unsigned, unsigned *, char *,
	    size_t);
	int (*compute_arguments)(struct rwa_compute *, struct rwa_argument *, unsigned, unsigned *, char *, size_t);
	/* (the K40's) a texture view over the same memory; looked up, not required */
	struct rwa_texture *(*texture_view)(struct rwa_texture *, const struct rwa_texture_shape *, char *, size_t);
	/* (the K40's) the same over a range of levels and slices (air_metal.h rwa_texture_subview) */
	struct rwa_texture *(*texture_subview)(struct rwa_texture *, const struct rwa_texture_shape *, unsigned,
	    unsigned, unsigned, unsigned, char *, size_t);
	/* (the K40's) -generateMipmapsForTexture: by the GPU (air_metal.h rwa_texture_mipmaps) */
	int (*texture_mipmaps)(struct rwa_texture *, char *, size_t);
	/* (the K40's) what rwa_render_draw takes beyond its first shape: bit 0, GPU-read indirect arguments */
	unsigned (*draw_features)(void);
	/* (the K40's) a blit encoder's buffer copy and fill, by the GPU (air_metal.h rwa_buffer_copy) */
	int (*buffer_copy)(struct rwa_buffer *, size_t, struct rwa_buffer *, size_t, size_t, char *, size_t);
	int (*buffer_fill)(struct rwa_buffer *, size_t, size_t, unsigned char, char *, size_t);
	int (*texture_copy)(struct rwa_texture *, unsigned, unsigned, const unsigned[3], struct rwa_texture *, unsigned,
	    unsigned, const unsigned[3], const unsigned[3], char *, size_t);
	int (*buffer_wait)(struct rwa_buffer *, unsigned, char *, size_t);
	/* (the K40's) rwa_finish in two halves: the wait off the encoding thread (AliothMetalCommandBuffer
	 * -aliothDeliverHandlers); looked up, not required */
	void *(*flush)(struct rwa_device *, unsigned);
	int (*fence_wait)(struct rwa_device *, void *, char *, size_t);
	/* (2026-12-10, W11 A1) a fence asked about without a wait, freedreno's kept-back submits sent first (air_metal.h
	 * rwa_fence_peek); looked up, not required: metal_submit_now=1 and metal_wait_batch=1 use it */
	int (*fence_peek)(struct rwa_device *, void *);
	/* (2026-12-22) rwa_fence_wait + the GPU's start and end of the submission, in its 19.2 MHz ticks; looked up,
	 * not required: metal_gpu_times=1 uses it */
	int (*fence_wait_times)(struct rwa_device *, void *, char *, size_t, unsigned, uint64_t *, uint64_t *);
	unsigned (*submit_mark)(struct rwa_device *);
	/* (the K40's) what sampling a texture reads, channel by channel (air_metal.h rwa_texture_swizzle) */
	int (*texture_swizzle)(struct rwa_texture *, const unsigned char *, char *, size_t);
	/* (the K40's, 11-16) an attachment's contents let go: a pass's DontCare store (air_metal.h rwa_texture_discard) */
	int (*texture_discard)(struct rwa_device *, struct rwa_texture *, char *, size_t);
	/* (2026-12-22, issue #11) a new texture set to zero bytes (air_metal.h rwa_texture_zero); looked up, not
	 * required: metal_zero_new (on by default since 12-23) uses it */
	int (*texture_zero)(struct rwa_texture *, char *, size_t);
	/* (2026-12-23) one aspect of a depth/stencil texture to or from bytes (air_metal.h rwa_texture_aspect_read and
	 * _write): metal_ds_blit=1's blits; and a new UBWC texture's flags cleared at once (rwa_texture_ubwc_clear):
	 * metal_ubwc_clear=1. Looked up, not required */
	int (*texture_aspect_read)(struct rwa_texture *, unsigned, unsigned, const unsigned *, const unsigned *,
	    unsigned, void *, size_t, size_t, char *, size_t);
	int (*texture_aspect_write)(struct rwa_texture *, unsigned, unsigned, const unsigned *, const unsigned *,
	    unsigned, const void *, size_t, size_t, char *, size_t);
	int (*texture_ubwc_clear)(struct rwa_texture *, char *, size_t);
	/* (the K40's, 11-16) occlusion queries for Metal's visibility results (air_metal.h rwa_query_*) */
	struct rwa_query *(*query_begin)(struct rwa_device *, unsigned, char *, size_t);
	int (*query_end)(struct rwa_query *, char *, size_t);
	int (*query_result)(struct rwa_query *, unsigned, uint64_t *, char *, size_t);
	void (*query_destroy)(struct rwa_query *);
	/* (2026-12-14, S2.5) the two pipelines with the constants a fold carries (metal_fnconst_fold=1; air_metal.h
	 * rwa_render_create_fc); looked up, not required -- without them nothing is folded */
	struct rwa_render *(*render_create_fc)(struct rwa_device *, const void *, size_t, const char *, const void *, size_t,
					       const char *, const struct rwa_render_shape *, struct rwa_stage_constants *,
					       struct rwa_stage_constants *, struct rwa_render_info *, char *, size_t);
	struct rwa_compute *(*compute_create_fc)(struct rwa_device *, const void *, size_t, const char *,
						 struct rwa_stage_constants *, struct rwa_compute_info *, char *, size_t);
} mesa;

/* (the K40's) rwa_draw_features() bits, as air_metal.h has them */
#define RWA_DRAW_INDIRECT       1u
#define RWA_DRAW_CLEAR_EACH     2u      /* (11-16) rwa_draw.clear_colors / clear_color_mask */
#define RWA_DRAW_DEPTH_CLAMP    4u      /* (11-16) rwa_draw.depth_clamp */
#define RWA_DRAW_TILE_RESOLVE   8u      /* (11-16) rwa_draw.tile_resolve_mask / tile_samples */
#define RWA_DRAW_RENDER_SIZE    16u     /* (12-12, S2.1) rwa_draw.render_width / render_height */
#define RWA_SPLIT_ZS_DEPTH   1u
#define RWA_SPLIT_ZS_STENCIL 2u

/*
 * (the K40's) ONE LOCK FOR THE COMPILER LIBRARY. Its device is one Gallium pipe_context, which is not thread-safe,
 * and since a command buffer's completed handlers wait for the GPU on a queue of their own (-aliothDeliverHandlers),
 * a handler -- or the last release of a resource it held -- can call in while another thread commits. So every call
 * that touches the context goes through a wrapper that holds this lock for the call (recursive: a handler run
 * inline may call back in). Not wrapped: what reads only (buffer_map and _size, the arguments of reflection), the
 * translation of module_argbufs, and fence_wait, whose whole point is to wait without it.
 */
static pthread_mutex_t alioth_gpu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;

/* (the K40's, 11-16) Mesa's shader disk cache for this process: in its own Library/Caches (an application's
 * container; a daemon's home), 64 MB at most, unless the process or boot-arg mesa_cache=0 says otherwise */
static void
alioth_shader_cache_env(void)
{
	char args[1024] = "", dir[1024];
	size_t len = sizeof(args) - 1;
	const char *home = getenv("HOME");

	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		args[0] = '\0';
	}
	/*
	 * (2026-12-14, S2.4) metal_fncache_keep=1: Apple's own cache of specialised functions kept across boots in this
	 * process. CoreAnimation's compositor on Metal asks for its shader variants by function constants
	 * (MetalContext::load_shader_function -> -newFunctionWithDescriptor:error:); each one Metal has not cached is a
	 * synchronous XPC request to MTLCompilerService on the render thread, 21-52 ms on this phone -- >90 % of the
	 * compositor's long frames at a screen's first opening (12-13/14, ca_frames=1). The cache is libCoreFSCache's
	 * libraries.data under Library/Caches/<bundle id>/com.apple.metal, and libCoreFSCache throws it away when
	 * kern.bootsessionuuid has changed for a com.apple.* bundle id (backboardd's) unless FS_CACHE_REUSE_ON_REBOOT=1
	 * (verify_list_file; work notes metal-fnconst-1214). Set here, in this process only: the variable also skips the
	 * file's version check for the process's other such caches. Helps from the second boot on a kept /private/var.
	 * Off by default.
	 */
	if (strstr(args, "metal_fncache_keep=1") != NULL) {
		setenv("FS_CACHE_REUSE_ON_REBOOT", "1", 1);
		rw_print("metal_fncache_keep=1: Apple's cache of specialised functions kept across boots here "
		         "(FS_CACHE_REUSE_ON_REBOOT=1)\n");
	}
	if (strstr(args, "mesa_cache=0") != NULL) {
		setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
		return;
	}
	/* (2026-12-08, W9 B1) mesa_cache_files=1: Mesa's multi-file cache (one file per entry) in place of its database,
	 * the default, whose every read and write takes a process mutex and two exclusive flocks (util/mesa_cache_db.c);
	 * the AIR translation cache was 2.7x slower on that database (b98). Off by default. */
	if (strstr(args, "mesa_cache_files=1") != NULL) {
		setenv("MESA_DISK_CACHE_MULTI_FILE", "1", 0);
	}
	if (getenv("MESA_SHADER_CACHE_DIR") == NULL && home != NULL && home[0] != 0) {
		snprintf(dir, sizeof(dir), "%s/Library/Caches/hakios-mesa", home);
		setenv("MESA_SHADER_CACHE_DIR", dir, 0);
	}
	setenv("MESA_SHADER_CACHE_MAX_SIZE", "64M", 0);
}

/* (the K40's, 11-16) the lock as the library's rwa_device_set_lock takes it: one level of the hold let go and taken */
static void alioth_lock_held(const char *what);
static void alioth_lock_letting_go(void);
static __thread const char *alioth_lock_name;   /* (the call this thread holds the lock for: alioth_lock_held) */
static void alioth_gpu_take(void *unused) { (void)unused; pthread_mutex_lock(&alioth_gpu); alioth_lock_held(alioth_lock_name); }
static void alioth_gpu_give(void *unused) { (void)unused; alioth_lock_letting_go(); pthread_mutex_unlock(&alioth_gpu); }

/*
 * (the K40's) metal_stats=1 (a boot-arg): where command buffers' time goes, one line every 2 s while they are
 * committed -- made to -commit (encode: the application's own work and its encoders'), -commit's recorded work (run)
 * and the library's draw calls inside it, the flush, the GPU (flush to its fence), waits for the GPU inside -commit
 * (finish: blits, signals, indirect draws) and in -waitUntilCompleted, the library's lock when another thread held
 * it, and CAMetalLayer's -nextDrawable. Off, it costs one test where it would measure.
 */
#include <mach/mach_time.h>
#include <os/lock.h>

enum { ST_ENCODE, ST_RUN, ST_DRAW, ST_FLUSH, ST_GPU, ST_FINISH, ST_WAIT, ST_LOCK, ST_DRAWABLE, ST_SIGNAL, ST_BLIT,
	ST_BLIT_GPU, ST_PIPELINE, ST_N };
static bool alioth_stats_on;
/* (the K40's, 11-16) and the longest of each in the window: a pipeline made, or a first draw compiling its shader
 * variant, mid-animation is one long stall, not a higher average */
static uint64_t alioth_stats_t[ST_N], alioth_stats_n[ST_N], alioth_stats_max[ST_N], alioth_stats_buffers,
	alioth_stats_since;
static uint64_t alioth_blit_kinds[8];   /* the processor's blits by AliothMetalBlit kind (fill, b2b, b2t, t2b, t2t, mips) */
/* (the K40's, 11-17) the window's longest hold of the library's lock, and by which call (alioth_lock_letting_go) */
static uint64_t alioth_lock_hold_max;
static const char *alioth_lock_hold_what;
/* (the K40's, 11-17) the device whose render pipelines' times the window says (rwa_device_pipeline_times) */
static struct rwa_device *alioth_stats_device;
static void (*alioth_pipeline_times)(struct rwa_device *, uint64_t[4]);
static void (*alioth_pipeline_modules)(struct rwa_device *, uint64_t[3]);
static void (*alioth_translation_times)(uint64_t[4]);
static void (*alioth_translation_disk)(uint64_t[3]);    /* (11-18) rwa_translation_disk */
/* (the K40's, 11-16) render passes in the window: all, multisample, resolved in the tiles, resolved by a blit */
static uint64_t alioth_pass_counts[4];
/* (the K40's, 11-16) memoryless textures made without memory, and of them given memory at a first real use (counted
 * whatever metal_stats says; said in its window line) */
static uint64_t alioth_memoryless_counts[2];
/* (2026-12-22, issue #11) metal_memoryless_pool=1 (alioth_mlpool_take below): in the window, [0] memoryless textures given
 * memory out of the pool, [1] its bytes, [2] memory given back to the pool, [3] memory the pool let go of (idle, over its
 * bound, memory pressure); and for the process, never zeroed, [0] taken out of it and [1] those bytes */
static uint64_t alioth_mlpool_counts[4];
static uint64_t alioth_mlpool_totals[2];
#define ALIOTH_MLPOOL_SLOTS 4                   /* textures' memory kept at most ... */
#define ALIOTH_MLPOOL_BYTES (256ull << 20)      /* ... and bytes (alioth_shape_bytes) ... */
#define ALIOTH_MLPOOL_IDLE_MS 2000ull           /* ... and how long unused */
static BOOL alioth_mlpool_on(void);
static unsigned alioth_mlpool_held_now(uint64_t *bytes);
/* (the K40's, 11-17) works in the window: taken from the pool, made fresh because it was empty (+[AliothMetalWork
 * allocWithZone:]) -- the run thread keeps more buffers in flight, so more works alive at once */
static uint64_t alioth_work_counts[2];
/* (2026-12-09, W10 P0.3) bytes zeroed for works taken from the pool (+allocWithZone:'s memset, or metal_work_lazy's
 * clear at recycle) -- counted whatever metal_stats says, said in its window */
static uint64_t alioth_work_zeroed;
/* (2026-12-09, W10 P0.3) metal_nocopy=1's mirrors in the window: [0] buffers and [1] textures made mirrors, [2] fills of
 * a GPU copy from the caller's memory and [3] their bytes, [4] copies back and [5] their bytes */
static uint64_t alioth_mirror_counts[6];
/* (2026-12-09, W10 P0.3) what the library bound (rwa_device_bind_counts; looked up, not required), its RWA_BC_* as
 * air_metal.h has them */
static unsigned (*alioth_bind_counts)(struct rwa_device *, uint64_t *, unsigned);
/* (2026-12-10, W10 P7.1) what the library refused or served short, for the process (rwa_refusal_counts; looked up, not
 * required), its RWA_RC_* as air_metal.h has them */
static unsigned (*alioth_refusal_counts)(uint64_t *, unsigned);
enum { RC_ROG, RC_ROG_REFUSED, RC_SATALPHA_REFUSED, RC_SATALPHA_PROBE, RC_SATALPHA_ONE, RC_N };
static void alioth_refused_line(void);
static void alioth_fold_line(void);     /* (2026-12-14, S2.5) metal_fnconst_fold's "stats: fnconst:" */
enum { BC_DRAWS, BC_CB, BC_CB_SAME, BC_CB_SKIPPED, BC_COPY_OFFSET, BC_COPY_OFFSET_BYTES, BC_COPY_REST, BC_COPY_REST_BYTES,
	BC_COPY_OTHER, BC_COPY_OTHER_BYTES, BC_COPY_TRIMMED_BYTES, BC_SB, BC_SB_SAME, BC_SB_SKIPPED, BC_VB, BC_VB_SAME,
	BC_VB_SKIPPED, BC_VIEWS, BC_VIEWS_SAME, BC_SAMPLERS, BC_SAMPLERS_SAME,
	/* (2026-12-10, W11 A2) metal_draw_lean=1's, then freedreno's (metal_state_stream=1, metal_keep_desc=1) */
	BC_LEAN_ATTACH, BC_LEAN_CHECKS, BC_LEAN_SCISSOR, BC_LEAN_IMAGES, BC_LEAN_IMAGES_SAME, BC_FD_STREAM_RINGS,
	BC_FD_STREAM_SKIPS, BC_FD_STREAM_BOS, BC_FD_STREAM_BO_BYTES, BC_FD_TABLE_RESERVED, BC_FD_DESC_SETS, BC_FD_DESC_KEPT,
	BC_N };

/*
 * (2026-12-12, S2.0 d) metal_stats=1's "stats: ca:" line: what CoreAnimation's compositor on Metal (ca_metal=1) asks of
 * this driver, and any process that asks the same -- render pipelines by kind since the device was opened (the
 * library's rwa_device_render_kinds: framebuffer fetch, 2 / 3+ colour attachments; looked up, not required), render
 * passes in the window by their colour attachments and a memoryless one among them, the memoryless textures' memory
 * made at a first use (counted always, like their number), the YCbCr copies' conversions (-aliothYCbCrUpdate: count,
 * pixels, the processor's time), and the flushes that waited (-commitAndWaitUntilSubmitted: count, time, longest).
 */
enum { CA_PASS_MRT2, CA_PASS_MRT3, CA_PASS_MEMORYLESS, CA_YCBCR, CA_YCBCR_PIXELS, CA_YCBCR_T, CA_WAITSUB, CA_WAITSUB_T,
	CA_WAITSUB_MAX, CA_N };
static uint64_t alioth_ca_counts[CA_N];
/* (counted whatever metal_stats says; never zeroed: a running total of memory made, NOT what is held -- a texture that
 * goes gives its memory back and is not taken off; 12-22: memory the pool gave again is not in it, alioth_mlpool_totals) */
static uint64_t alioth_memoryless_bytes;
static unsigned (*alioth_render_kinds)(struct rwa_device *, uint64_t *, unsigned);
enum { RK_PIPELINES, RK_FBFETCH, RK_FBFETCH_ABOVE0, RK_MRT2, RK_MRT3, RK_N };   /* (air_metal.h's RWA_RK_*) */

static void
alioth_ca_count(unsigned which, uint64_t n)
{
	if (alioth_stats_on) {
		__atomic_fetch_add(&alioth_ca_counts[which], n, __ATOMIC_RELAXED);
	}
}

/* (2026-12-09, W10 P0.3) a mirror's copy counted: `which` 2 a fill from the caller's memory, 4 a copy back */
static int alioth_work_lazy(void);      /* (W10 P2a, with the work pool) */

static void
alioth_mirror_count(unsigned which, uint64_t bytes)
{
	__atomic_fetch_add(&alioth_mirror_counts[which], 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&alioth_mirror_counts[which + 1], bytes, __ATOMIC_RELAXED);
}

/* (the K40's, 11-16) boot-arg metal_lazy_memoryless=0: memoryless textures get their memory when made, as before */
static BOOL
alioth_lazy_memoryless(void)
{
	static dispatch_once_t once;
	static BOOL lazy = YES;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		lazy = !(sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 &&
		    strstr(args, "metal_lazy_memoryless=0") != NULL);
	});
	return lazy;
}

/*
 * (2026-12-22, issue #11) NEW TEXTURES AND BUFFERS READ AS ZEROS before their first write, as Apple's do (measured:
 * metal2vulkan fresh_contents.rs). Ours are given memory freedreno's BO cache or the kernel's kept buffers (gpu_keep)
 * held for an earlier owner, its pixels still in it; only memory new from the kernel is zeroed. A texture of
 * -newTextureWithDescriptor: is cleared by the GPU when made (air_metal.c rwa_texture_zero, under the library's lock;
 * a compressed one through a map), a buffer of -newBufferWithLength: is zeroed by the processor. Not covered:
 * memoryless textures (nothing may read them), textures over IOSurfaces or buffers (their memory is the surface's or
 * the buffer's), and the no-copy buffers of metal_nocopy=1 (the caller's own pages).
 * (2026-12-23) THE DEFAULT: System Check 47's metal.fresh.contents passed with it on the phone (owner: a fix the phone
 * proved is the default). Boot-arg metal_zero_new=0: new memory handed out as it comes, as before.
 */
static BOOL
alioth_zero_new(void)
{
	static dispatch_once_t once;
	static BOOL on = YES;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && bootarg_off(args, "metal_zero_new")) {
			on = NO;
			rw_print("metal_zero_new=0: new textures and buffers are handed out as their memory comes, "
			    "not set to zero (as before 12-23)\n");
		}
	});
	return on;
}

/*
 * (2026-12-23, System Check 47 metal.apple.ds.copy and metal.apple.stencil.masks) boot-arg metal_ds_blit=1, off by
 * default: the blit encoder copies DEPTH AND STENCIL between textures and buffers, an aspect at a time, as Metal lays
 * them out -- the depth a 4-byte float per texel (2 bytes of Depth16Unorm), the stencil a byte per texel. Which aspect:
 * MTLBlitOptionDepthFromDepthStencil (1) or MTLBlitOptionStencilFromDepthStencil (2) for Depth32Float_Stencil8, the one
 * the format has for the others (a Stencil8 attachment is a Depth32Float_Stencil8 underneath, its stencil the copy's).
 * Off: the options are dropped and the copy goes through -getBytes: / -replaceRegion:, which the library refuses for a
 * depth or stencil texture, so nothing is written (the 0xEE of the cases' buffers stayed) -- as before. A copy between
 * two such textures is the GPU's already (rwa_texture_copy: freedreno's z/s blit moves both planes); with this switch
 * the processor's road for it (metal_gpu_t2t=0) copies each aspect too instead of refusing the format.
 * (2026-12-23) THE DEFAULT: System Check 49 on the phone (night4, w23-gmemccu + metal_ds_blit=1) passed
 * metal.apple.ds.copy with it, where the build without it failed (32 of 32 texels wrong); the graphics gate with it
 * on had no failure the base did not have. Boot-arg metal_ds_blit=0: the options dropped, as before.
 */
static BOOL
alioth_ds_blit_on(void)
{
	static dispatch_once_t once;
	static BOOL on = YES;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && bootarg_off(args, "metal_ds_blit")) {
			on = NO;
			rw_print("metal_ds_blit=0: depth/stencil blit options dropped, the copy refused as before 12-23\n");
		}
	});
	return on;
}

/*
 * (2026-12-23) boot-arg metal_ubwc_clear=1, off by default: a new texture with UBWC compression gets its compression
 * flags cleared when it is made (air_metal.c rwa_texture_ubwc_clear), not at its first GPU write. freedreno 25.0.7
 * already clears them before any write (realloc_bo sets needs_ubwc_clear for every new UBWC resource, and the first
 * batch that writes it runs fd6_clear_ubwc in its prologue, before that batch's tile loads) -- so a pass that loads a
 * new texture is covered; what is not is a READ before any write (sampled, -getBytes:, a copy's source), which decodes
 * the earlier owner's flags. metal_zero_new (on by default) clears the whole texture and so its flags too; this is the
 * cheaper road for metal_zero_new=0, and a second for every texture it does not reach.
 */
static BOOL
alioth_ubwc_clear_on(void)
{
	static dispatch_once_t once;
	static BOOL on;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;
		const char *at;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 &&
		    (at = strstr(args, "metal_ubwc_clear=1")) != NULL && (at == args || at[-1] == ' ')) {
			on = YES;
			rw_print("metal_ubwc_clear=1: a new UBWC texture's compression flags are cleared when it is "
			    "made\n");
		}
	});
	return on;
}

/*
 * (2026-12-26, issue #19) metal_split_zs: a pass whose depth and stencil attachments are two textures (Depth32Float
 * + Stencil8, as Subway Surfers, Temple Run and Hungry Shark make them) is drawn through one combined target
 * (AliothMetalSplitZS, the library's rwa_split_zs_begin / rwa_split_zs_finish -- @ShouChenICU's patch). On by default
 * since 2026-12-26 (System Check's metal.depth.split on our phone; the reporter's games): metal_split_zs=0 gives the old
 * refusal back -- such a pass encoded with neither attachment and a Depth32Float + Stencil8 pipeline refused, the black
 * screens of the issue.
 */
static BOOL
alioth_split_zs_on(void)
{
	static dispatch_once_t once;
	static BOOL on = YES;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && bootarg_off(args, "metal_split_zs")) {
			on = NO;
			rw_print("metal_split_zs=0: a pass with separate depth and stencil attachments is refused, as before "
			    "2026-12-26\n");
		}
	});
	return on;
}

static BOOL
alioth_swizzle_is_identity(MTLTextureSwizzleChannels s)
{
	return s.red == MTLTextureSwizzleRed && s.green == MTLTextureSwizzleGreen && s.blue == MTLTextureSwizzleBlue &&
	    s.alpha == MTLTextureSwizzleAlpha;
}
static mach_timebase_info_data_t alioth_timebase;
static id (*alioth_next_drawable_imp)(id, SEL);

/*
 * (2026-12-13, S2.4) counts that are never zeroed, for ca_frames=1's breakdown of one long frame of the window server
 * (inject.c reads them before and after each frame: alioth_frame_mark / alioth_frame_say, at the end of this file):
 * metal_stats=1's kinds (their times and counts; so with metal_stats=1 only) and, counted always, textures made (their
 * bytes and the time making them took), textures over IOSurfaces, the processor's writes of texels (-replaceRegion:)
 * and the YCbCr copies' conversions.
 */
enum { FC_TEXTURES, FC_TEXTURE_BYTES, FC_TEXTURE_T, FC_SURFACES, FC_SURFACE_T, FC_WRITES, FC_WRITE_BYTES, FC_WRITE_T,
	FC_YCBCR, FC_YCBCR_T, FC_FUNCTIONS, FC_FUNCTION_T, FC_BITCODES, FC_BITCODE_T, FC_N };
static uint64_t alioth_frame_t[ST_N], alioth_frame_n[ST_N], alioth_frame_c[FC_N];

static void
alioth_frame_count(unsigned which, uint64_t n)
{
	__atomic_fetch_add(&alioth_frame_c[which], n, __ATOMIC_RELAXED);
}

static void
alioth_stat(unsigned which, uint64_t since)
{
	if (alioth_stats_on) {
		uint64_t took = mach_absolute_time() - since;
		uint64_t was = __atomic_load_n(&alioth_stats_max[which], __ATOMIC_RELAXED);

		__atomic_fetch_add(&alioth_frame_t[which], took, __ATOMIC_RELAXED);    /* (S2.4, never zeroed) */
		__atomic_fetch_add(&alioth_frame_n[which], 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&alioth_stats_t[which], took, __ATOMIC_RELAXED);
		__atomic_fetch_add(&alioth_stats_n[which], 1, __ATOMIC_RELAXED);
		while (took > was && !__atomic_compare_exchange_n(&alioth_stats_max[which], &was, took, false,
		    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		}
	}
}

static double
alioth_ms(uint64_t ticks)
{
	return (double)ticks * alioth_timebase.numer / alioth_timebase.denom / 1e6;
}

/* (the K40's) a mach time as the seconds Metal's GPUStartTime and kin are in (CACurrentMediaTime's); 0 for never */
static CFTimeInterval
alioth_host_seconds(uint64_t t)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return t == 0 ? 0.0 : (double)t * tb.numer / tb.denom / 1e9;
}

/* each total over its count, in ms (0 for none) */
static double
alioth_stat_avg(const uint64_t *t, const uint64_t *n, unsigned which)
{
	return n[which] != 0 ? alioth_ms(t[which]) / (double)n[which] : 0.0;
}

/*
 * (2026-12-10, W11 A1) THE SUBMIT / WAIT PATH, its switches -- each off by default, read once when the device is made
 * (alioth_w11_setup; until then all off). Measured on Flutter Check's Runner (12-10): the path is ~25 % of the process,
 * ~7 submits and ~2 waits a frame, every command buffer one submit, one WAIT_FENCE and two queue hops of ours.
 *   metal_nodefer=1     the probe: HAKIOS_FD_NODEFER set in this process (tools/mesa/fd-nodefer.patch, as gl_nodefer=1
 *                       sets it for OpenGL ES) -- freedreno sends every submit to the kernel at once and keeps none back
 *                       to merge; one boot against one without says whether kept-back submits leave the GPU idle
 *   metal_submit_now=1  a command buffer's work sent to the kernel at its commit: rwa_fence_peek right after rwa_flush
 *                       (-aliothDeliverHandlers), so that no buffer's work waits for the wait queue to reach it
 *   metal_wait_batch=1  the wait queue waits once for the newest fence of the buffers flushed so far and completes those
 *                       before it in commit order (-[AliothMetalCommandQueue aliothAwait:device:cut:then:])
 *   metal_few_hops=1    fewer queue hops: a commit puts no block on the run queue while its drain is running anyway
 *                       (-aliothCommitInOrder:), and a buffer's handlers for a named completion queue go there as one
 *                       block, not one each (-aliothDeliverAll:)
 */
static struct { BOOL nodefer, submit_now, wait_batch, few_hops, gpu_times; } alioth_w11;

/* (2026-12-10, W11 A2) metal_draw_lean=1 (mesa_available, with the library's HAKIOS_METAL_DRAW_LEAN): -runDraw: reads
 * the rwa_* pointers out of our own objects' ivars (alioth_rwa_*), a message only for any other class */
static BOOL alioth_draw_lean;
static BOOL alioth_visibility_pass = YES;

/* (2026-12-12, S2.1) metal_mixed_sizes=1 (mesa_available, with the library's HAKIOS_METAL_MIXED_SIZES and freedreno's
 * HAKIOS_FDM_MIXED_SYSMEM): a render pass whose attachments differ in size is drawn over the smallest of them, and the
 * encoder says so (alioth_pass_mixed) */
static BOOL alioth_mixed_sizes;

static void
alioth_w11_setup(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1100] = "";
		size_t len = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
			return;
		}
		alioth_w11.nodefer = strstr(args, "metal_nodefer=1") != NULL;
		alioth_w11.submit_now = strstr(args, "metal_submit_now=1") != NULL;
		alioth_w11.wait_batch = strstr(args, "metal_wait_batch=1") != NULL;
		alioth_w11.few_hops = strstr(args, "metal_few_hops=1") != NULL;
		/* (the default since 2026-12-23, owner: what is fixed is the default; graphics gate 1222-225802:
		 * metal.gputime fixed. metal_gpu_times=0: the host's times, as before) */
		alioth_w11.gpu_times = strstr(args, "metal_gpu_times=0") == NULL;
		if (!alioth_w11.gpu_times) {
			rw_print("metal_gpu_times=0: GPUStartTime / GPUEndTime are the host's, as before 2026-12-23\n");
		}
		if (alioth_w11.nodefer) {
			/* (read by freedreno at its first submit, after this: set before device_open) */
			setenv("HAKIOS_FD_NODEFER", "1", 0);
			rw_print("metal_nodefer=1: freedreno sends every submit of this process at once (HAKIOS_FD_NODEFER)\n");
		}
		if (alioth_w11.submit_now || alioth_w11.wait_batch || alioth_w11.few_hops) {
			rw_print("W11 submit/wait switches:%s%s%s\n", alioth_w11.submit_now ? " metal_submit_now=1" : "",
			    alioth_w11.wait_batch ? " metal_wait_batch=1" : "", alioth_w11.few_hops ? " metal_few_hops=1" : "");
		}
	});
}

/* (2026-12-10, W11 A1) metal_stats=1: the submit / wait path counted, said a second in the window's line -- flushes and
 * of them sent at commit (metal_submit_now), fence waits and of them those that slept (50 us or more) and how long,
 * blocks put on the wait queue and buffers completed in a batch without a sleep of their own (metal_wait_batch),
 * handlers delivered and blocks put on completion queues for them, blocks put on the run queue */
enum { SW_FLUSH, SW_SENT, SW_WAIT, SW_SLEPT, SW_SLEPT_T, SW_HOP, SW_BATCHED, SW_HANDLER, SW_HANDLER_HOP, SW_RUN_HOP,
	SW_N };
static uint64_t alioth_sw_counts[SW_N];

static void
alioth_sw_count(unsigned which, uint64_t n)
{
	if (alioth_stats_on) {
		__atomic_fetch_add(&alioth_sw_counts[which], n, __ATOMIC_RELAXED);
	}
}

/* (2026-12-10, W11 A1) a mach time for a metal_stats=1 measure only (0 when it is off: alioth_stat ignores it then) */
static uint64_t
alioth_stat_now(void)
{
	return alioth_stats_on ? mach_absolute_time() : 0;
}

/* (2026-12-10, W11 A1) rwa_fence_wait, counted with metal_stats=1: every wait, and those that slept */
static int
alioth_fence_wait(struct rwa_device *device, void *fence, char *why, size_t size)
{
	uint64_t t0 = alioth_stat_now();
	int rc = mesa.fence_wait(device, fence, why, size);

	if (alioth_stats_on) {
		uint64_t took = mach_absolute_time() - t0;

		alioth_sw_count(SW_WAIT, 1);
		if (alioth_ms(took) >= 0.05) {
			alioth_sw_count(SW_SLEPT, 1);
			alioth_sw_count(SW_SLEPT_T, took);
		}
	}
	return rc;
}

/*
 * (2026-12-22, metal_gpu_times=1) The GPU's always-on ticks (19.2 MHz, counted from when the GPU block was powered up)
 * as mach time. One crystal drives both clocks, so they differ by an offset only, and the buffers themselves tell it:
 * a buffer is seen done (`seen`, mach) after the GPU ended it, so seen - end is the offset plus a wake-up, and the
 * smallest such difference is the best estimate. Learnt again when the GPU's counter goes back by more than a second
 * (the GPU block powered up again; buffers of two queues may be looked at a little out of order).
 */
static os_unfair_lock alioth_gt_lock = OS_UNFAIR_LOCK_INIT;
static BOOL alioth_gt_have;
static int64_t alioth_gt_offset;        /* mach ticks */
static uint64_t alioth_gt_last;         /* the GPU end looked at last, in its ticks */

static uint64_t
alioth_gpu_ticks_mach(uint64_t ticks)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	/* ns = ticks * 10^9 / 19.2 MHz = ticks * 625 / 12; mach = ns * denom / numer */
	return (uint64_t)((__uint128_t)ticks * 625u * tb.denom / ((__uint128_t)12u * tb.numer));
}

static void
alioth_gpu_times_mach(uint64_t start, uint64_t end, uint64_t seen, uint64_t *mstart, uint64_t *mend)
{
	uint64_t s = alioth_gpu_ticks_mach(start), e = alioth_gpu_ticks_mach(end);
	int64_t diff = (int64_t)(seen - e);

	os_unfair_lock_lock(&alioth_gt_lock);
	if (!alioth_gt_have || end + 19200000u < alioth_gt_last || diff < alioth_gt_offset) {
		alioth_gt_offset = diff;
		alioth_gt_have = YES;
	}
	alioth_gt_last = end;
	*mstart = (uint64_t)((int64_t)s + alioth_gt_offset);
	*mend = (uint64_t)((int64_t)e + alioth_gt_offset);
	os_unfair_lock_unlock(&alioth_gt_lock);
}

/* (2026-12-10, W11 A1) the window's submit / wait line, a second (alioth_stats_commit) */
static void
alioth_sw_line(double seconds)
{
	uint64_t c[SW_N];

	for (unsigned i = 0; i < SW_N; i++) {
		c[i] = __atomic_exchange_n(&alioth_sw_counts[i], 0, __ATOMIC_RELAXED);
	}
	if (seconds <= 0.0 || c[SW_FLUSH] + c[SW_WAIT] + c[SW_RUN_HOP] == 0) {
		return;
	}
	rw_print("stats: submit/wait a second: %.1f flushes (%.1f sent at commit), %.1f fence waits (%.1f slept, %.2f ms "
	    "each), %.1f blocks on the wait queue, %.1f buffers completed in a batch, %.1f handlers (%.1f blocks on "
	    "completion queues), %.1f blocks on the run queue\n", c[SW_FLUSH] / seconds, c[SW_SENT] / seconds,
	    c[SW_WAIT] / seconds, c[SW_SLEPT] / seconds, c[SW_SLEPT] ? alioth_ms(c[SW_SLEPT_T]) / (double)c[SW_SLEPT] : 0.0,
	    c[SW_HOP] / seconds, c[SW_BATCHED] / seconds, c[SW_HANDLER] / seconds, c[SW_HANDLER_HOP] / seconds,
	    c[SW_RUN_HOP] / seconds);
}

/* (2026-12-12, S2.0 d) the window's "stats: ca:" line (alioth_ca_counts above), when there is anything to say */
static void
alioth_ca_line(double seconds)
{
	uint64_t c[CA_N], rk[RK_N] = { 0 };

	for (unsigned i = 0; i < CA_N; i++) {
		c[i] = __atomic_exchange_n(&alioth_ca_counts[i], 0, __ATOMIC_RELAXED);
	}
	if (alioth_render_kinds != NULL && alioth_stats_device != NULL) {
		(void)alioth_render_kinds(alioth_stats_device, rk, RK_N);
	}
	if (seconds <= 0) {
		seconds = 1;
	}
	if (rk[RK_PIPELINES] + c[CA_PASS_MRT2] + c[CA_PASS_MRT3] + c[CA_YCBCR] + c[CA_WAITSUB] == 0) {
		return;
	}
	rw_print("stats: ca: render pipelines so far %llu: %llu read the framebuffer (%llu an attachment above 0), %llu with 2 "
	    "colour attachments, %llu with 3 or more; render passes %.1f/s with 2 colour attachments, %.1f/s with 3 or more, "
	    "%.1f/s with a memoryless one; memoryless textures given memory so far %.1f MB (and kept memory again so far "
	    "%.1f MB, metal_memoryless_pool=1); YCbCr copies %.1f/s (%.2f Mpx/s), "
	    "%.2f ms of the processor each; flushes that waited (-commitAndWaitUntilSubmitted) %.1f/s, %.3f ms each, the "
	    "longest %.2f ms\n", (unsigned long long)rk[RK_PIPELINES], (unsigned long long)rk[RK_FBFETCH],
	    (unsigned long long)rk[RK_FBFETCH_ABOVE0], (unsigned long long)rk[RK_MRT2], (unsigned long long)rk[RK_MRT3],
	    c[CA_PASS_MRT2] / seconds, c[CA_PASS_MRT3] / seconds, c[CA_PASS_MEMORYLESS] / seconds,
	    __atomic_load_n(&alioth_memoryless_bytes, __ATOMIC_RELAXED) / 1048576.0,
	    __atomic_load_n(&alioth_mlpool_totals[1], __ATOMIC_RELAXED) / 1048576.0, c[CA_YCBCR] / seconds,
	    c[CA_YCBCR_PIXELS] / seconds / 1e6, c[CA_YCBCR] ? alioth_ms(c[CA_YCBCR_T]) / (double)c[CA_YCBCR] : 0.0,
	    c[CA_WAITSUB] / seconds, c[CA_WAITSUB] ? alioth_ms(c[CA_WAITSUB_T]) / (double)c[CA_WAITSUB] : 0.0,
	    alioth_ms(c[CA_WAITSUB_MAX]));
}

/* at each -commit: the window's line once 2 s have passed (whichever thread sees it first prints it) */
static void
alioth_stats_commit(void)
{
	uint64_t now = mach_absolute_time(), since = __atomic_load_n(&alioth_stats_since, __ATOMIC_RELAXED);
	uint64_t t[ST_N], n[ST_N], longest[ST_N], buffers;

	if (!alioth_stats_on) {
		return;
	}
	__atomic_fetch_add(&alioth_stats_buffers, 1, __ATOMIC_RELAXED);
	if (since == 0) {
		(void)__atomic_compare_exchange_n(&alioth_stats_since, &since, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
		return;
	}
	if (alioth_ms(now - since) < 2000.0 ||
	    !__atomic_compare_exchange_n(&alioth_stats_since, &since, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		return;
	}
	buffers = __atomic_exchange_n(&alioth_stats_buffers, 0, __ATOMIC_RELAXED);
	for (unsigned i = 0; i < ST_N; i++) {
		t[i] = __atomic_exchange_n(&alioth_stats_t[i], 0, __ATOMIC_RELAXED);
		n[i] = __atomic_exchange_n(&alioth_stats_n[i], 0, __ATOMIC_RELAXED);
		longest[i] = __atomic_exchange_n(&alioth_stats_max[i], 0, __ATOMIC_RELAXED);
	}
	if (n[ST_PIPELINE] != 0) {
		/* (11-17: the library's lock is no longer held while it translates and compiles, rwa_device_set_lock) */
		rw_print("stats: %llu pipelines made, %.2f ms each, %.1f ms in all, the longest %.2f ms; the longest draw "
		         "%.2f ms, the longest wait for the lock %.2f ms\n",
		         (unsigned long long)n[ST_PIPELINE], alioth_stat_avg(t, n, ST_PIPELINE), alioth_ms(t[ST_PIPELINE]),
		         alioth_ms(longest[ST_PIPELINE]), alioth_ms(longest[ST_DRAW]), alioth_ms(longest[ST_LOCK]));
	}
	/* (11-17) where making render pipelines went: AIR -> NIR, the two stages, the rest (a NIR cache, if worth it) */
	if (alioth_pipeline_times != NULL && alioth_stats_device != NULL) {
		uint64_t pt[4];

		alioth_pipeline_times(alioth_stats_device, pt);
		if (pt[0] != 0) {
			uint64_t mods[3] = { 0 };

			if (alioth_pipeline_modules != NULL) {
				alioth_pipeline_modules(alioth_stats_device, mods);
			}
			rw_print("stats: %llu render pipelines, a pipeline: %.2f ms translating its AIR, %.2f ms making its two "
			         "stages, %.2f ms the rest; so far %llu pipelines of %llu distinct vertex and %llu distinct "
			         "fragment modules\n", (unsigned long long)pt[0], pt[1] / 1e6 / pt[0], pt[2] / 1e6 / pt[0],
			         pt[3] / 1e6 / pt[0], (unsigned long long)mods[0], (unsigned long long)mods[1],
			         (unsigned long long)mods[2]);
		}
		/* (11-17) and the frontend's own split of each translation: reading, the body, the rest */
		uint64_t tt[4] = { 0 };

		if (alioth_translation_times != NULL) {
			alioth_translation_times(tt);
		}
		if (tt[0] != 0) {
			rw_print("stats: %llu translations, one: %.3f ms reading the module, %.3f ms translating its body, %.3f ms "
			         "structurizing and the rest\n", (unsigned long long)tt[0], tt[1] / 1e6 / tt[0], tt[2] / 1e6 / tt[0],
			         tt[3] / 1e6 / tt[0]);
		}
		/* (11-18) and the translation cache on disk: found there (and how long taking one out took) or not */
		uint64_t td[3] = { 0 };

		if (alioth_translation_disk != NULL) {
			alioth_translation_disk(td);
		}
		if (td[0] + td[1] != 0) {
			rw_print("stats: translations on disk: %llu found, %.3f ms taking one out; %llu not found (translated and "
			         "put there)\n", (unsigned long long)td[0], td[0] ? td[2] / 1e6 / td[0] : 0.0,
			         (unsigned long long)td[1]);
		}
	}
	/* (11-17) who held the lock longest in the window, when that was 2 ms or more */
	const char *hold_what = alioth_lock_hold_what;
	uint64_t hold = __atomic_exchange_n(&alioth_lock_hold_max, 0, __ATOMIC_RELAXED);

	if (alioth_ms(hold) >= 2.0) {
		rw_print("stats: the library's lock held longest %.2f ms, for %s\n", alioth_ms(hold),
		         hold_what != NULL ? hold_what : "?");
	}
	uint64_t kinds[8];

	for (unsigned i = 0; i < 8; i++) {
		kinds[i] = __atomic_exchange_n(&alioth_blit_kinds[i], 0, __ATOMIC_RELAXED);
	}
	uint64_t passes[4];

	for (unsigned i = 0; i < 4; i++) {
		passes[i] = __atomic_exchange_n(&alioth_pass_counts[i], 0, __ATOMIC_RELAXED);
	}
	if (passes[0] != 0) {
		rw_print("stats: %llu render passes, %llu of them multisample: %llu resolved in the tiles, %llu by a blit; "
		         "memoryless textures so far %llu, %llu of them given memory at a first use (%llu of those the memory of "
		         "one that went, metal_memoryless_pool=1)\n",
		         (unsigned long long)passes[0], (unsigned long long)passes[1], (unsigned long long)passes[2],
		         (unsigned long long)passes[3], (unsigned long long)alioth_memoryless_counts[0],
		         (unsigned long long)alioth_memoryless_counts[1],
		         (unsigned long long)__atomic_load_n(&alioth_mlpool_totals[0], __ATOMIC_RELAXED));
	}
	/* (2026-12-22, issue #11) metal_memoryless_pool=1's window: reuses, memory given back and let go of, what it holds */
	if (alioth_mlpool_on()) {
		uint64_t ml[4], held_bytes = 0;

		for (unsigned i = 0; i < 4; i++) {
			ml[i] = __atomic_exchange_n(&alioth_mlpool_counts[i], 0, __ATOMIC_RELAXED);
		}
		unsigned held = alioth_mlpool_held_now(&held_bytes);

		if (ml[0] + ml[2] + ml[3] != 0 || held != 0) {
			rw_print("stats: memoryless pool: %llu memoryless textures given kept memory (%.1f MB not allocated again), "
			         "%llu gave theirs back, %llu let go of (unused %llu ms, over %u or %llu MB, memory pressure); %u "
			         "kept now (%.1f MB); so far %llu reused (%.1f MB)\n", (unsigned long long)ml[0],
			         ml[1] / 1048576.0, (unsigned long long)ml[2], (unsigned long long)ml[3], ALIOTH_MLPOOL_IDLE_MS,
			         ALIOTH_MLPOOL_SLOTS, ALIOTH_MLPOOL_BYTES >> 20, held, held_bytes / 1048576.0,
			         (unsigned long long)__atomic_load_n(&alioth_mlpool_totals[0], __ATOMIC_RELAXED),
			         __atomic_load_n(&alioth_mlpool_totals[1], __ATOMIC_RELAXED) / 1048576.0);
		}
	}
	alioth_ca_line(alioth_ms(now - since) / 1000.0);        /* (2026-12-12, S2.0 d) */
	uint64_t reused = __atomic_exchange_n(&alioth_work_counts[0], 0, __ATOMIC_RELAXED);
	uint64_t fresh = __atomic_exchange_n(&alioth_work_counts[1], 0, __ATOMIC_RELAXED);

	if (reused + fresh != 0) {
		rw_print("stats: works: %llu from the pool, %llu made fresh (it was empty)\n", (unsigned long long)reused,
		    (unsigned long long)fresh);
	}
	/* (2026-12-09, W10 P0.3) what clearing the pooled works cost, the mirrors' copies, and what the library bound */
	uint64_t zeroed = __atomic_exchange_n(&alioth_work_zeroed, 0, __ATOMIC_RELAXED);

	if (reused != 0) {
		rw_print("stats: works zeroed: %llu bytes for %llu from the pool (%.0f a work%s)\n",
		    (unsigned long long)zeroed, (unsigned long long)reused, (double)zeroed / (double)reused,
		    alioth_work_lazy() == 1 ? ", up to their counts at recycle: metal_work_lazy=1" :
		    alioth_work_lazy() == 2 ? ", at recycle and whole when checked: metal_work_lazy=2" : "");
	}
	uint64_t mc[6];

	for (unsigned i = 0; i < 6; i++) {
		mc[i] = __atomic_exchange_n(&alioth_mirror_counts[i], 0, __ATOMIC_RELAXED);
	}
	if (mc[0] + mc[1] + mc[2] + mc[4] != 0) {
		rw_print("stats: nocopy: %llu buffers and %llu textures made mirrors; %llu fills from the caller's memory "
		    "(%.1f KB), %llu copies back (%.1f KB)\n", (unsigned long long)mc[0], (unsigned long long)mc[1],
		    (unsigned long long)mc[2], mc[3] / 1024.0, (unsigned long long)mc[4], mc[5] / 1024.0);
	}
	uint64_t bc[BC_N] = { 0 };

	/* (counted under the library's lock, so read under it; when another thread has it, left for the next window
	 * rather than waited for -- this line must not be what the window measures) */
	if (alioth_bind_counts != NULL && alioth_stats_device != NULL && pthread_mutex_trylock(&alioth_gpu) == 0) {
		alioth_bind_counts(alioth_stats_device, bc, BC_N);
		pthread_mutex_unlock(&alioth_gpu);
	}
	if (bc[BC_DRAWS] != 0) {
		rw_print("stats: binds in %llu draws: constant buffers %llu (%llu the same as held, %llu not bound again), "
		    "shader buffers %llu (%llu, %llu), vertex buffers %llu (%llu, %llu), sampler views %llu (%llu kept), "
		    "samplers %llu (%llu kept)\n", (unsigned long long)bc[BC_DRAWS], (unsigned long long)bc[BC_CB],
		    (unsigned long long)bc[BC_CB_SAME], (unsigned long long)bc[BC_CB_SKIPPED], (unsigned long long)bc[BC_SB],
		    (unsigned long long)bc[BC_SB_SAME], (unsigned long long)bc[BC_SB_SKIPPED], (unsigned long long)bc[BC_VB],
		    (unsigned long long)bc[BC_VB_SAME], (unsigned long long)bc[BC_VB_SKIPPED],
		    (unsigned long long)bc[BC_VIEWS], (unsigned long long)bc[BC_VIEWS_SAME],
		    (unsigned long long)bc[BC_SAMPLERS], (unsigned long long)bc[BC_SAMPLERS_SAME]);
		/* (2026-12-10, W11 A2) what the per-draw switches skipped; a library without them fills fewer and these read 0.
		 * The descriptor sets freedreno made are counted whatever the switches say (the baseline for metal_keep_desc) */
		rw_print("stats: per draw: attachment checks skipped %llu, stages' binding checks skipped %llu, scissors not "
		    "set again %llu, images %llu (%llu kept) [metal_draw_lean]; freedreno: %llu state rings without a BO "
		    "reference, %llu BO lookups skipped, %llu streaming BOs (%.1f KB), %llu submits with tables made their "
		    "size [metal_state_stream]; descriptor sets made %llu, slots kept %llu [metal_keep_desc]\n",
		    (unsigned long long)bc[BC_LEAN_ATTACH], (unsigned long long)bc[BC_LEAN_CHECKS],
		    (unsigned long long)bc[BC_LEAN_SCISSOR], (unsigned long long)bc[BC_LEAN_IMAGES],
		    (unsigned long long)bc[BC_LEAN_IMAGES_SAME], (unsigned long long)bc[BC_FD_STREAM_RINGS],
		    (unsigned long long)bc[BC_FD_STREAM_SKIPS], (unsigned long long)bc[BC_FD_STREAM_BOS],
		    bc[BC_FD_STREAM_BO_BYTES] / 1024.0, (unsigned long long)bc[BC_FD_TABLE_RESERVED],
		    (unsigned long long)bc[BC_FD_DESC_SETS], (unsigned long long)bc[BC_FD_DESC_KEPT]);
	}
	if (bc[BC_COPY_OFFSET] + bc[BC_COPY_OTHER] != 0) {
		rw_print("stats: constant copies: %llu for their offset (%.1f KB), %llu of them the rest of the buffer "
		    "(%.1f KB), %llu other (%.1f KB); %.1f KB left out past the last read\n",
		    (unsigned long long)bc[BC_COPY_OFFSET], bc[BC_COPY_OFFSET_BYTES] / 1024.0,
		    (unsigned long long)bc[BC_COPY_REST], bc[BC_COPY_REST_BYTES] / 1024.0,
		    (unsigned long long)bc[BC_COPY_OTHER], bc[BC_COPY_OTHER_BYTES] / 1024.0,
		    bc[BC_COPY_TRIMMED_BYTES] / 1024.0);
	}
	alioth_refused_line();          /* (2026-12-10, W10 P7.1) */
	alioth_fold_line();             /* (2026-12-14, S2.5) */
	alioth_sw_line(alioth_ms(now - since) / 1000.0);        /* (2026-12-10, W11 A1) */
	if (n[ST_BLIT] != 0) {
		rw_print("stats: the processor's blits: %llu fill, %llu buffer to buffer, %llu buffer to texture, %llu texture "
		         "to buffer, %llu texture to texture, %llu mipmaps\n", (unsigned long long)kinds[0],
		         (unsigned long long)kinds[1], (unsigned long long)kinds[2], (unsigned long long)kinds[3],
		         (unsigned long long)kinds[4], (unsigned long long)kinds[5]);
	}
	rw_print("stats: %.1f s, %llu buffers (%.0f/s); a buffer: encode %.2f ms, run %.2f ms (%.1f draws, %.2f ms of "
	         "them in the library), flush %.2f ms, GPU %.2f ms after it (%llu fenced); finish %llu x %.2f ms (%llu "
	         "blits by the processor, %llu by the GPU without a wait, %llu signals set after the fence), "
	         "waitUntilCompleted %llu x %.2f ms, lock held elsewhere %llu x %.2f ms, nextDrawable %llu x %.2f ms\n",
	         alioth_ms(now - since) / 1000.0, (unsigned long long)buffers,
	         (double)buffers * 1000.0 / alioth_ms(now - since), alioth_stat_avg(t, n, ST_ENCODE),
	         alioth_stat_avg(t, n, ST_RUN), buffers != 0 ? (double)n[ST_DRAW] / (double)buffers : 0.0,
	         buffers != 0 ? alioth_ms(t[ST_DRAW]) / (double)buffers : 0.0, alioth_stat_avg(t, n, ST_FLUSH),
	         alioth_stat_avg(t, n, ST_GPU), (unsigned long long)n[ST_GPU], (unsigned long long)n[ST_FINISH],
	         alioth_stat_avg(t, n, ST_FINISH), (unsigned long long)n[ST_BLIT], (unsigned long long)n[ST_BLIT_GPU],
	         (unsigned long long)n[ST_SIGNAL],
	         (unsigned long long)n[ST_WAIT], alioth_stat_avg(t, n, ST_WAIT),
	         (unsigned long long)n[ST_LOCK], alioth_stat_avg(t, n, ST_LOCK), (unsigned long long)n[ST_DRAWABLE],
	         alioth_stat_avg(t, n, ST_DRAWABLE));
}

/*
 * (2026-12-23, Yamanote Rush's frame rate) boot-arg metal_draw_phases=1 (read in mesa_available): where ONE draw's
 * processor time goes, a "stats: draw phases:" line every 2 s while command buffers run, whatever metal_stats says.
 * metal_stats=1 says a scene's command buffer of ~200 draws spends 17-22 ms in the library (55-85 us a draw; the title
 * screen 3.3 ms for 60, the GPU not saturated) and 60 frames a second leave ~20 us a draw. Microseconds a draw:
 * -runDraw:'s own part before the call (the work's arguments gathered into the library's tables), the call (the
 * library's lock and the library), and inside the library its phases (air_metal.c rwa_device.draw_phases, set by
 * HAKIOS_METAL_DRAW_PHASES=1; rwa_device_draw_phases, looked up, not required). "The lock and the call itself" is
 * the call less the library's phases. A diagnostic, off by default: off, -runDraw: tests one flag twice.
 */
static BOOL alioth_draw_phases;
static unsigned (*alioth_draw_phase_counts)(struct rwa_device *, uint64_t *, unsigned);
/* air_metal.h's RWA_DP_*: [DP_DRAWS] a count, the rest ns */
enum { DP_DRAWS, DP_COMPILE_WAIT, DP_CHECKS, DP_BIND_CHECKS, DP_FRAMEBUFFER, DP_STATE, DP_VERTEX_BUFFERS, DP_STAGE_WALK,
	DP_STAGE_BIND, DP_DRAW_VBO, DP_REST, DP_N };
/* -runDraw:'s own: [0] mach ticks before the call, [1] in it, [2] draws; and the window's start */
static uint64_t alioth_dp_own[3], alioth_dp_since;

/* (2026-12-23) metal_draw_phases=1: one draw's two parts as -runDraw: saw them */
static void
alioth_phase_draw(uint64_t began, uint64_t called, uint64_t done)
{
	__atomic_fetch_add(&alioth_dp_own[0], called - began, __ATOMIC_RELAXED);
	__atomic_fetch_add(&alioth_dp_own[1], done - called, __ATOMIC_RELAXED);
	__atomic_fetch_add(&alioth_dp_own[2], 1, __ATOMIC_RELAXED);
}

/* (2026-12-23) metal_draw_phases=1: at each -commit, the window's line once 2 s have passed (as alioth_stats_commit) */
static void
alioth_phases_commit(void)
{
	static mach_timebase_info_data_t tb;
	uint64_t now = mach_absolute_time(), since = __atomic_load_n(&alioth_dp_since, __ATOMIC_RELAXED);
	uint64_t own[3], lib[DP_N] = { 0 };
	double us[DP_N] = { 0 }, in_lib = 0.0;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	if (since == 0) {
		(void)__atomic_compare_exchange_n(&alioth_dp_since, &since, now, false, __ATOMIC_RELAXED,
		    __ATOMIC_RELAXED);
		return;
	}
	double seconds = (double)(now - since) * tb.numer / tb.denom / 1e9;

	if (seconds < 2.0 ||
	    !__atomic_compare_exchange_n(&alioth_dp_since, &since, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		return;
	}
	for (unsigned i = 0; i < 3; i++) {
		own[i] = __atomic_exchange_n(&alioth_dp_own[i], 0, __ATOMIC_RELAXED);
	}
	/* (summed under the library's lock, so read under it; when another thread has it, left for the next window --
	 * each side is averaged over its own draws) */
	if (alioth_draw_phase_counts != NULL && alioth_stats_device != NULL &&
	    pthread_mutex_trylock(&alioth_gpu) == 0) {
		(void)alioth_draw_phase_counts(alioth_stats_device, lib, DP_N);
		pthread_mutex_unlock(&alioth_gpu);
	}
	if (own[2] == 0 && lib[DP_DRAWS] == 0) {
		return;
	}
	double n = own[2] != 0 ? (double)own[2] : 1.0;
	double before = (double)own[0] * tb.numer / tb.denom / 1e3 / n;
	double call = (double)own[1] * tb.numer / tb.denom / 1e3 / n;

	if (lib[DP_DRAWS] == 0) {
		rw_print("stats: draw phases: %llu draws in %.1f s, a draw %.2f us before the call (its arguments "
		    "gathered) + %.2f us in the call; the library timed none (no rwa_device_draw_phases, or "
		    "HAKIOS_METAL_DRAW_PHASES not 1)\n", (unsigned long long)own[2], seconds, before, call);
		return;
	}
	for (unsigned i = DP_COMPILE_WAIT; i < DP_N; i++) {
		us[i] = (double)lib[i] / 1e3 / (double)lib[DP_DRAWS];
		in_lib += us[i];
	}
	rw_print("stats: draw phases: %llu draws in %.1f s, a draw %.2f us before the call (its arguments gathered) + "
	    "%.2f us in the call; in the library (%llu draws) %.2f us: compile wait %.2f, checks %.2f, binding checks "
	    "%.2f, framebuffer %.2f, state %.2f, vertex buffers %.2f, stage walk and constant buffers %.2f, shader "
	    "buffers / images / views / samplers %.2f, draw_vbo %.2f, clears and the rest %.2f; the lock and the call "
	    "itself %.2f us\n", (unsigned long long)own[2], seconds, before, call, (unsigned long long)lib[DP_DRAWS],
	    in_lib, us[DP_COMPILE_WAIT], us[DP_CHECKS], us[DP_BIND_CHECKS], us[DP_FRAMEBUFFER], us[DP_STATE],
	    us[DP_VERTEX_BUFFERS], us[DP_STAGE_WALK], us[DP_STAGE_BIND], us[DP_DRAW_VBO], us[DP_REST], call - in_lib);
}

/*
 * (the K40's, 11-16) metal_stats=1: a render pass counted for the window's line, and the first 24 different SHAPES of
 * pass a process makes said once each -- each attachment's pixel format (MTLPixelFormat's number), sample count, load
 * and store action (Metal's numbers), resolve and whether it is done in the tiles; the depth/stencil; a visibility
 * buffer. What an engine's passes ask of the GPU's tile memory, read off the log.
 */
static void
alioth_pass_census(MTLRenderPassDescriptor *descriptor, unsigned tileMask)
{
	static uint32_t seen[24];
	static unsigned seen_count;
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
	char line[600];
	size_t used = 0;
	BOOL multisample = NO, blit = NO, memoryless = NO;
	unsigned colours = 0;

	if (!alioth_stats_on) {
		return;
	}
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *a = [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		id t = [a texture];

		if (t != nil) {
			/* (2026-12-12, S2.0 d) for the "stats: ca:" line: colour attachments, a memoryless one among them */
			colours++;
			memoryless |= [t storageMode] == MTLStorageModeMemoryless;
		}
		if (t == nil || used >= sizeof(line) - 120) {
			continue;
		}
		multisample |= [t sampleCount] > 1;
		blit |= [a resolveTexture] != nil && !(tileMask & (1u << i)) && [t sampleCount] > 1;
		used += (size_t)snprintf(line + used, sizeof(line) - used, "colour %u: %lu x%lu load %lu store %lu%s%s%s; ", i,
		    (unsigned long)[t pixelFormat], (unsigned long)[t sampleCount], (unsigned long)[a loadAction],
		    (unsigned long)[a storeAction], [a resolveTexture] != nil ? " -> resolve" : "",
		    [a resolveTexture] == nil ? "" : tileMask & (1u << i) ? " in the tiles" : " by a blit",
		    /* (2026-12-12, S2.1) which attachment is CoreAnimation's memoryless one */
		    [t storageMode] == MTLStorageModeMemoryless ? " memoryless" : "");
	}
	id z = [[descriptor depthAttachment] texture], s = [[descriptor stencilAttachment] texture];

	if ((z != nil || s != nil) && used < sizeof(line) - 120) {
		id zs = z != nil ? z : s;

		multisample |= [zs sampleCount] > 1;
		used += (size_t)snprintf(line + used, sizeof(line) - used, "depth/stencil: %lu x%lu, depth load %lu store %lu, "
		    "stencil load %lu store %lu; ", (unsigned long)[zs pixelFormat], (unsigned long)[zs sampleCount],
		    (unsigned long)(z != nil ? [[descriptor depthAttachment] loadAction] : 0),
		    (unsigned long)(z != nil ? [[descriptor depthAttachment] storeAction] : 0),
		    (unsigned long)(s != nil ? [[descriptor stencilAttachment] loadAction] : 0),
		    (unsigned long)(s != nil ? [[descriptor stencilAttachment] storeAction] : 0));
	}
	if ([descriptor visibilityResultBuffer] != nil && used < sizeof(line) - 40) {
		used += (size_t)snprintf(line + used, sizeof(line) - used, "visibility buffer; ");
	}
	__atomic_fetch_add(&alioth_pass_counts[0], 1, __ATOMIC_RELAXED);
	if (colours >= 2) {
		alioth_ca_count(colours == 2 ? CA_PASS_MRT2 : CA_PASS_MRT3, 1);
	}
	if (memoryless) {
		alioth_ca_count(CA_PASS_MEMORYLESS, 1);
	}
	if (multisample) {
		__atomic_fetch_add(&alioth_pass_counts[1], 1, __ATOMIC_RELAXED);
	}
	if (tileMask != 0) {
		__atomic_fetch_add(&alioth_pass_counts[2], 1, __ATOMIC_RELAXED);
	}
	if (blit) {
		__atomic_fetch_add(&alioth_pass_counts[3], 1, __ATOMIC_RELAXED);
	}
	/* (FNV-1a of the line: the same shape said once) */
	uint32_t h = 2166136261u;
	BOOL fresh = YES;

	for (size_t i = 0; i < used; i++) {
		h = (h ^ (uint8_t)line[i]) * 16777619u;
	}
	os_unfair_lock_lock(&lock);
	for (unsigned i = 0; i < seen_count && fresh; i++) {
		fresh = seen[i] != h;
	}
	if (fresh && seen_count < 24) {
		seen[seen_count++] = h;
	} else {
		fresh = NO;
	}
	os_unfair_lock_unlock(&lock);
	if (fresh) {
		rw_print("pass shape: %s(MTLPixelFormat / sample count / MTLLoadAction / MTLStoreAction numbers)\n", line);
	}
}

/*
 * (2026-12-12, S2.1 bug 2) metal_stats=1: THE TEXTURE CENSUS. CoreAnimation's CAShapeLayer drew nothing on Metal and
 * nothing was refused or failed (ca_metal_probe, 12-12; the OpenGL ES arm draws it) -- so its fill is a texture this
 * driver makes, fills or samples wrong, or one it is never given. Each of these said once per shape, the first 96 of
 * each kind:
 *   - "texture census: made": a texture of -newTextureWithDescriptor: (its format, type, size, usage, storage, swizzle);
 *   - "texture census: upload": the processor's bytes into one (-replaceRegion:, which a buffer-to-texture blit goes
 *     through too): the region, the row length, how many of its texels are not all zero and the largest byte -- an
 *     empty coverage mask says the content never came, a full one that sampling it loses it;
 *   - "texture census: draw": a pipeline's label, the fragment textures it is drawn with and the colour attachments.
 * MTLPixelFormat's numbers (1 A8Unorm, 10 R8Unorm, 80 BGRA8Unorm, 115 RGBA16Float), the swizzle as MTLTextureSwizzle's
 * (0 zero, 1 one, 2 red .. 5 alpha) when it is not the identity, storage as MTLStorageMode's (0 shared, 2 private,
 * 3 memoryless). Read off the log at the next run; nothing else changes.
 */
enum { CENSUS_MADE, CENSUS_UPLOAD, CENSUS_DRAW, CENSUS_KINDS };

/* (2026-12-22, #11) what the census asks of a sampler and a depth/stencil state (AliothMetalSampler,
 * AliothMetalDepthStencilState, below) */
@protocol AliothCensusState
@optional
- (MTLSamplerDescriptor *)aliothDescriptor;
- (const char *)aliothSummary;
@end

static NSUInteger alioth_texel_bytes(NSUInteger format);

static BOOL
alioth_census_fresh(unsigned kind, const char *key, size_t n)
{
	static uint32_t seen[CENSUS_KINDS][96];
	static unsigned count[CENSUS_KINDS];
	static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
	uint32_t h = 2166136261u;       /* (FNV-1a, as alioth_pass_census) */
	BOOL fresh = YES;

	for (size_t i = 0; i < n; i++) {
		h = (h ^ (uint8_t)key[i]) * 16777619u;
	}
	os_unfair_lock_lock(&lock);
	for (unsigned i = 0; i < count[kind] && fresh; i++) {
		fresh = seen[kind][i] != h;
	}
	if (fresh && count[kind] < 96) {
		seen[kind][count[kind]++] = h;
	} else {
		fresh = NO;
	}
	os_unfair_lock_unlock(&lock);
	return fresh;
}

/* printf onto the end of `line`, never past `room` */
static void __attribute__((format(printf, 4, 5)))
alioth_census_add(char *line, size_t room, size_t *used, const char *format, ...)
{
	va_list ap;
	int n;

	if (*used + 1 >= room) {
		return;
	}
	va_start(ap, format);
	n = vsnprintf(line + *used, room - *used, format, ap);
	va_end(ap);
	*used = n < 0 ? *used : MIN(*used + (size_t)n, room - 1);
}

/* a texture in these lines: MTLPixelFormat, its size when `sizes`, storage, and the swizzle when not the identity */
static void
alioth_census_texture(id texture, BOOL sizes, char *line, size_t room, size_t *used)
{
	id<MTLTexture> t = texture;

	if (t == nil) {
		alioth_census_add(line, room, used, "nil");
		return;
	}
	if (![t respondsToSelector:@selector(pixelFormat)] || ![t respondsToSelector:@selector(storageMode)]) {
		alioth_census_add(line, room, used, "a %s", object_getClassName(t));
		return;
	}
	MTLTextureSwizzleChannels s = [t respondsToSelector:@selector(swizzle)] ? [t swizzle] :
	    MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
	    MTLTextureSwizzleAlpha);

	alioth_census_add(line, room, used, "fmt %lu", (unsigned long)[t pixelFormat]);
	if (sizes) {
		alioth_census_add(line, room, used, " %lux%lu", (unsigned long)[t width], (unsigned long)[t height]);
	}
	alioth_census_add(line, room, used, " storage %lu", (unsigned long)[t storageMode]);
	if (!alioth_swizzle_is_identity(s)) {
		alioth_census_add(line, room, used, " swizzle %u%u%u%u", (unsigned)s.red, (unsigned)s.green, (unsigned)s.blue,
		    (unsigned)s.alpha);
	}
}

/* a texture made by -newTextureWithDescriptor: (lazy: a memoryless one whose memory comes at its first use) */
static void
alioth_census_made(id texture, MTLTextureDescriptor *d, BOOL lazy)
{
	char key[160], line[320];
	size_t k = 0, used = 0;

	if (!alioth_stats_on || texture == nil) {
		return;
	}
	alioth_census_add(key, sizeof(key), &k, "%lu %lu %d ", (unsigned long)[d textureType], (unsigned long)[d usage],
	    [d mipmapLevelCount] > 1);
	alioth_census_texture(texture, NO, key, sizeof(key), &k);
	if (!alioth_census_fresh(CENSUS_MADE, key, k)) {
		return;
	}
	alioth_census_texture(texture, YES, line, sizeof(line), &used);
	alioth_census_add(line, sizeof(line), &used, ", type %lu, usage %#lx, %lu levels, %lu samples%s",
	    (unsigned long)[d textureType], (unsigned long)[d usage], (unsigned long)[d mipmapLevelCount],
	    (unsigned long)[d sampleCount], lazy ? ", memory at its first use" : "");
	rw_print("texture census: made: %s\n", line);
}

/* the processor's bytes into a texture (-replaceRegion:...), before they are written */
static void
alioth_census_upload(id texture, MTLRegion region, NSUInteger level, const void *bytes, NSUInteger stride)
{
	id<MTLTexture> t = texture;
	char key[96], line[400];
	size_t k = 0, used = 0;

	if (!alioth_stats_on || t == nil || bytes == NULL) {
		return;
	}
	NSUInteger format = [t pixelFormat], texel = alioth_texel_bytes(format);

	alioth_census_add(key, sizeof(key), &k, "%lu %lux%lux%lu %lu", (unsigned long)format,
	    (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)region.size.depth,
	    (unsigned long)level);
	if (!alioth_census_fresh(CENSUS_UPLOAD, key, k)) {
		return;
	}
	alioth_census_texture(t, YES, line, sizeof(line), &used);
	alioth_census_add(line, sizeof(line), &used, ": region %lux%lux%lu at %lu,%lu level %lu, rows of %lu bytes",
	    (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)region.size.depth,
	    (unsigned long)region.origin.x, (unsigned long)region.origin.y, (unsigned long)level, (unsigned long)stride);
	/* (one plane, whole-byte texels, at most 64 MB looked at) */
	NSUInteger row = region.size.width * texel, step = stride != 0 ? stride : row, rows = region.size.height;

	if (texel != 0 && region.size.depth <= 1 && row * rows <= ((NSUInteger)64 << 20)) {
		unsigned long texels = 0, lit = 0, top = 0;

		for (NSUInteger y = 0; y < rows; y++) {
			const uint8_t *p = (const uint8_t *)bytes + y * step;

			for (NSUInteger x = 0; x < region.size.width; x++, p += texel) {
				BOOL any = NO;

				for (NSUInteger c = 0; c < texel; c++) {
					any |= p[c] != 0;
					top = MAX(top, (unsigned long)p[c]);
				}
				texels++;
				lit += any ? 1 : 0;
			}
		}
		alioth_census_add(line, sizeof(line), &used, ": %lu of %lu texels not all zero, the largest byte %lu", lit,
		    texels, top);
	} else {
		alioth_census_add(line, sizeof(line), &used, ": texels not looked at (%lu bytes a texel)",
		    (unsigned long)texel);
	}
	rw_print("texture census: upload: %s\n", line);
}

/* (2026-12-22, #11) the fragment samplers bound (filters: N nearest, L linear, - no mip; the s,t address modes as
 * MTLSamplerAddressMode's numbers, 0 clamp-to-edge .. 2 repeat), and the depth/stencil state with its reference --
 * Maps' satellite tiles came out in hard-edged blocks with diagonal edges and a checkerboard: nearest filtering, or a
 * stencil that keeps tile levels apart, would each give that. An inline `constexpr sampler` is in the shader, not
 * here */
static void
alioth_census_state(char *line, size_t size, size_t *used, char *key, size_t ksize, size_t *k, const id *samplers,
    unsigned nsamplers, id depth, const unsigned *reference)
{
	static const char filter[] = "NLB", mip[] = "-NL";
	unsigned shown = 0;

	for (unsigned i = 0; i < nsamplers; i++) {
		MTLSamplerDescriptor *d = [samplers[i] respondsToSelector:@selector(aliothDescriptor)] ?
		    [(id<AliothCensusState>)samplers[i] aliothDescriptor] : nil;

		if (d == nil) {
			continue;
		}
		char one[64];
		snprintf(one, sizeof(one), " [%u] min %c mag %c mip %c addr %lu,%lu", i, filter[[d minFilter] % 3],
		    filter[[d magFilter] % 3], mip[[d mipFilter] % 3], (unsigned long)[d sAddressMode],
		    (unsigned long)[d tAddressMode]);
		alioth_census_add(line, size, used, "%s%s", shown++ == 0 ? "; samplers" : "", one);
		alioth_census_add(key, ksize, k, "%s", one);
	}
	if (shown == 0) {
		alioth_census_add(line, size, used, "; no sampler bound");
	}
	if (depth != nil && [depth respondsToSelector:@selector(aliothSummary)]) {
		const char *summary = [(id<AliothCensusState>)depth aliothSummary];

		alioth_census_add(line, size, used, "; %s, stencil reference %u/%u", summary, reference[0],
		    reference[1]);
		alioth_census_add(key, ksize, k, "; %s", summary);
	}
}

/* a draw: the pipeline's label, its MTLPrimitiveType (0 point, 1 line, 2 line strip, 3 triangle, 4 triangle strip), the
 * fragment textures bound, the colour attachments; and the samplers and the depth/stencil state (above) */
static void
alioth_census_draw(id pipeline, NSUInteger primitive, const id *textures, unsigned count, const id *color,
    unsigned colors, const id *samplers, unsigned nsamplers, id depth, const unsigned *reference)
{
	char key[600], line[900];
	size_t k = 0, used = 0;

	if (!alioth_stats_on) {
		return;
	}
	NSString *label = [pipeline respondsToSelector:@selector(label)] ? [pipeline label] : nil;
	const char *name = label != nil ? [label UTF8String] : "(no label)";

	alioth_census_add(key, sizeof(key), &k, "%s %lu;", name, (unsigned long)primitive);
	alioth_census_add(line, sizeof(line), &used, "%s, primitive %lu, samples", name, (unsigned long)primitive);
	for (unsigned i = 0; i < count; i++) {
		if (textures[i] == nil) {
			continue;
		}
		alioth_census_add(key, sizeof(key), &k, " %u ", i);
		alioth_census_texture(textures[i], NO, key, sizeof(key), &k);
		alioth_census_add(line, sizeof(line), &used, " [%u] ", i);
		alioth_census_texture(textures[i], YES, line, sizeof(line), &used);
	}
	alioth_census_add(line, sizeof(line), &used, "%s into", count == 0 ? " nothing" : "");
	alioth_census_add(key, sizeof(key), &k, ";");
	for (unsigned i = 0; i < colors; i++) {
		alioth_census_add(key, sizeof(key), &k, " %u ", i);
		alioth_census_texture(color[i], NO, key, sizeof(key), &k);
		alioth_census_add(line, sizeof(line), &used, " [%u] ", i);
		alioth_census_texture(color[i], YES, line, sizeof(line), &used);
	}
	alioth_census_state(line, sizeof(line), &used, key, sizeof(key), &k, samplers, nsamplers, depth, reference);
	if (alioth_census_fresh(CENSUS_DRAW, key, k)) {
		rw_print("texture census: draw: %s\n", line);
	}
}

/*
 * (2026-12-23) metal_draw_trace=N (a boot-arg; a diagnostic, off by default): ONE FRAME'S WHOLE DRAW LIST, as
 * "draw trace:" lines on the console. Yamanote Rush (Unity, URP) draws its UI hints nowhere while its other text
 * draws, and Unity's UI masks are stencil work -- but the census above says each pass SHAPE once (metal_stats=1) and
 * nothing of the draws inside a pass or the state each is made with. So about N seconds after the process's first
 * command buffer, one frame -- from a present (-presentDrawable:) to the next, or the next 8 command buffers in a
 * process that does not present -- is said whole, in the order it is encoded:
 *   - each render pass: its attachments (MTLPixelFormat, sample count, size, load and store actions, clear values,
 *     resolves and how), its draws counted at its end with its final depth/stencil store actions;
 *   - each draw: its pipeline -- each stage's function name and the FNV-1a of its AIR and name, which is the HASH of
 *     metal_dump_air=1's air-NAME-HASH.bc (Unity names every function xlatMtlMain) --, primitive, counts, cull mode
 *     and winding, the depth/stencil state (compare and write; per face the stencil compare, its fail / depth-fail /
 *     pass operations, read and write masks) with the reference values in force, each colour attachment's blend and
 *     write mask, the scissor and viewport, and the fragment stage's textures and samplers;
 *   - each compute dispatch (its kernel, its grid) and each blit (its kind).
 * A texture is "#" and six hex digits of its address, so a render target can be followed to where it is sampled. A
 * copy goes to drawtrace-PID-K.txt in the process's temporary directory: a frame of many draws is many lines, and the
 * console may lose some of them.
 * The second trigger: a file named hk-draw-trace appearing in that same temporary directory records the next frame --
 * looked for at most once a second, at a -commit, and taken away when seen, so making it again asks again: a frame
 * later in a game, at the screen in question. metal_draw_trace=file: that trigger only.
 * Off, it costs one test of alioth_trace_live at each draw (one at each pass, dispatch and blit) and one at each
 * -commit; the -presentDrawable: hooks are installed only when it is on. Every Metal process of the boot traces unless
 * metal_draw_trace_procs=NAME[,NAME...] names some (alioth_trace_proc_named; metal_procs= says which system programs
 * get the device, not which trace).
 */
#include <sys/stat.h>
#include <sys/uio.h>

enum { TRACE_OFF, TRACE_TIMED, TRACE_FILE };
#define ALIOTH_TRACE_LINES 4000         /* lines a frame says at most (the frame's ends are said past them) */
static int alioth_trace_live;           /* a frame is being said: the one test a draw makes */
static int alioth_trace_mode;           /* TRACE_TIMED (N s, and the file) or TRACE_FILE; set once, at the load */
static unsigned alioth_trace_seconds;
static uint64_t alioth_trace_second;    /* mach ticks in a second */
static char alioth_trace_dir[900], alioth_trace_file[1024];
static os_unfair_lock alioth_trace_lock = OS_UNFAIR_LOCK_INIT;          /* the frame's state below */
static os_unfair_lock alioth_trace_out_lock = OS_UNFAIR_LOCK_INIT;      /* its file copy: written, opened, closed */
static struct {
	uint64_t first, due, next_look, pending_since, began;
	int pending;                    /* TRACE_TIMED / TRACE_FILE: a frame is asked for; 0: none */
	BOOL timed_done, by_present;    /* the N s frame was taken; this frame ends at a present (not 8 buffers) */
	unsigned presents, buffers, frames;
	unsigned lines, passes, draws, dispatches, blits;
	int out;                        /* the frame's file copy; -1: none */
	ino_t seen_ino;                 /* a trigger file that could not be taken away, so it asks once */
	time_t seen_mtime;
} alioth_trace = { .out = -1 };
static __thread int alioth_trace_presenting;    /* (a present's hooks inside one another count once) */

/* (2026-12-23, metal_draw_trace=N) what a draw's line says of its pipeline, made with it only while the trace is on:
 * each stage's function name and the FNV-1a of its AIR and name (as air_metal.c's module_hash, metal_dump_air=1's file
 * name; a kernel in stage[0]), and what its descriptor gave of the colour attachments, the blend and the formats */
struct alioth_trace_pipe {
	char stage[2][96];
	unsigned color_count, sample_count, depth_format, stencil_format;
	unsigned color_format[8];
	struct rwa_color_blend blend[8];
	struct rwa_vertex_layout layout[RWA_MAX_VERTEX_BUFFERS];        /* (2027-01-02) the vertex descriptor's */
	struct rwa_vertex_attribute attribute[RWA_MAX_VERTEX_ATTRIBUTES];
};

static void
alioth_trace_stage(char *out, size_t room, id function, NSData *air)
{
	const char *name = function != nil ? [[function name] UTF8String] : NULL;
	const uint8_t *b = air != nil ? (const uint8_t *)[air bytes] : NULL;
	size_t n = air != nil ? [air length] : 0;
	uint64_t h = 14695981039346656037ull;

	if (function == nil) {
		snprintf(out, room, "none");
		return;
	}
	for (size_t i = 0; b != NULL && i < n; i++) {
		h = (h ^ b[i]) * 1099511628211ull;
	}
	for (const char *p = name; p != NULL && *p != '\0'; p++) {
		h = (h ^ (uint8_t)*p) * 1099511628211ull;
	}
	snprintf(out, room, "%s-%016llx", name != NULL ? name : "?", (unsigned long long)h);
}

/* a render pipeline's (from -newRenderPipelineStateWithDescriptor:'s shape and stages); freed with the pipeline */
static struct alioth_trace_pipe *
alioth_trace_pipe_render(const struct rwa_render_shape *shape, id vertex, NSData *vertex_air, id fragment,
    NSData *fragment_air)
{
	struct alioth_trace_pipe *p = hm_calloc(2024, 1, sizeof(*p));

	if (p == NULL) {
		return NULL;
	}
	alioth_trace_stage(p->stage[0], sizeof(p->stage[0]), vertex, vertex_air);
	alioth_trace_stage(p->stage[1], sizeof(p->stage[1]), fragment, fragment_air);
	p->color_count = MIN(shape->color_count, 8u);
	p->sample_count = shape->sample_count;
	p->depth_format = shape->depth_format;
	p->stencil_format = shape->stencil_format;
	memcpy(p->color_format, shape->color_format, sizeof(p->color_format));
	memcpy(p->blend, shape->color_blend, sizeof(p->blend));
	memcpy(p->layout, shape->vertex_layout, sizeof(p->layout));
	memcpy(p->attribute, shape->vertex_attribute, sizeof(p->attribute));
	return p;
}

/* (2027-01-02) how many different vertices a draw's indices name, and how many the GPU has to run when it remembers the
 * last 32: a mesh that shares no vertex between its triangles reads each as often as it names it */
static void
alioth_trace_indices(const void *indices, bool wide, size_t count, size_t *different, size_t *run)
{
	size_t room = wide ? (size_t)1 << 24 : 65536;
	uint8_t *seen = hm_calloc(2027, room / 8, 1);
	uint32_t last[32];
	unsigned at = 0;

	*different = *run = 0;
	memset(last, 0xff, sizeof(last));
	for (size_t i = 0; seen != NULL && i < count; i++) {
		uint32_t v = wide ? ((const uint32_t *)indices)[i] : ((const uint16_t *)indices)[i];
		bool held = false;

		if (v < room && !(seen[v / 8] & 1u << v % 8)) {
			seen[v / 8] |= (uint8_t)(1u << v % 8);
			(*different)++;
		}
		for (unsigned k = 0; k < 32 && !held; k++) {
			held = last[k] == v;
		}
		if (!held) {
			last[at++ % 32] = v;
			(*run)++;
		}
	}
	hm_free(seen);
}

static unsigned
alioth_trace_id(id object)
{
	return (unsigned)(((uintptr_t)object >> 4) & 0xffffff);
}

/* a texture in a trace line: its "#" name, MTLPixelFormat, sample count, size; its type when not 2D, memoryless */
static void
alioth_trace_texture(char *line, size_t room, size_t *used, id texture)
{
	id<MTLTexture> t = texture;

	if (t == nil) {
		alioth_census_add(line, room, used, "none");
		return;
	}
	if (![t respondsToSelector:@selector(pixelFormat)] || ![t respondsToSelector:@selector(storageMode)]) {
		alioth_census_add(line, room, used, "#%06x a %s", alioth_trace_id(t), object_getClassName(t));
		return;
	}
	alioth_census_add(line, room, used, "#%06x %lu x%lu %lux%lu", alioth_trace_id(t),
	    (unsigned long)[t pixelFormat], (unsigned long)[t sampleCount], (unsigned long)[t width],
	    (unsigned long)[t height]);
	if ([t textureType] != MTLTextureType2D && [t textureType] != MTLTextureType2DMultisample) {
		alioth_census_add(line, room, used, " type %lu", (unsigned long)[t textureType]);
	}
	if ([t storageMode] == MTLStorageModeMemoryless) {
		alioth_census_add(line, room, used, " memoryless");
	}
}

/* a bound sampler: its filters (N nearest, L linear; mip - none), address modes, compare function when it has one */
static void
alioth_trace_sampler(char *line, size_t room, size_t *used, unsigned index, id sampler)
{
	static const char filter[] = "NLB", mip[] = "-NL";
	MTLSamplerDescriptor *d = [sampler respondsToSelector:@selector(aliothDescriptor)] ?
	    [(id<AliothCensusState>)sampler aliothDescriptor] : nil;

	if (d == nil) {
		alioth_census_add(line, room, used, " [%u] #%06x", index, alioth_trace_id(sampler));
		return;
	}
	alioth_census_add(line, room, used, " [%u] min %c mag %c mip %c addr %lu,%lu", index,
	    filter[[d minFilter] % 3], filter[[d magFilter] % 3], mip[[d mipFilter] % 3],
	    (unsigned long)[d sAddressMode], (unsigned long)[d tAddressMode]);
	if ([d compareFunction] != MTLCompareFunctionNever) {
		alioth_census_add(line, room, used, " compare %lu", (unsigned long)[d compareFunction]);
	}
}

/* One sentence of the trace: on the console (rw_print, "draw trace:"), split at a "; " where it would not fit
 * rw_print's line, and whole into the frame's file copy. The first ALIOTH_TRACE_LINES a frame; `always` past them. */
static void alioth_trace_say(BOOL always, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void
alioth_trace_say(BOOL always, const char *format, ...)
{
	char text[3100];
	va_list ap;
	size_t n, at = 0;
	unsigned line = __atomic_add_fetch(&alioth_trace.lines, 1, __ATOMIC_RELAXED);

	if (!always && line > ALIOTH_TRACE_LINES) {
		if (line == ALIOTH_TRACE_LINES + 1) {
			rw_print("draw trace: more than %u lines in this frame: the rest are not said\n",
			    ALIOTH_TRACE_LINES);
		}
		return;
	}
	va_start(ap, format);
	vsnprintf(text, sizeof(text), format, ap);
	va_end(ap);
	n = strlen(text);
	os_unfair_lock_lock(&alioth_trace_out_lock);
	if (alioth_trace.out >= 0) {
		struct iovec v[2] = { { text, n }, { "\n", 1 } };

		(void)writev(alioth_trace.out, v, 2);
	}
	os_unfair_lock_unlock(&alioth_trace_out_lock);
	for (BOOL first = YES; at < n; first = NO) {
		size_t take = MIN(n - at, (size_t)880);

		for (size_t k = take; at + take < n && k > 600; k--) {
			if (text[at + k - 2] == ';' && text[at + k - 1] == ' ') {
				take = k;
				break;
			}
		}
		rw_print("draw trace: %s%.*s\n", first ? "" : "... ", (int)take, text + at);
		at += take;
	}
}

/* a blit encoder's copy, fill or mipmaps (AliothMetalBlit's kinds, in their order): what from, what into */
static void
alioth_trace_blit(int kind, id source, id destination, id buffer)
{
	static const char *const kinds[] = { "fill", "buffer to buffer", "buffer to texture", "texture to buffer",
	    "texture to texture", "mipmaps", "resolve" };
	char line[700];
	size_t used = 0;
	id ends[2] = { source, destination };

	__atomic_add_fetch(&alioth_trace.blits, 1, __ATOMIC_RELAXED);
	alioth_census_add(line, sizeof(line), &used, "blit (command buffer #%06x): %s", alioth_trace_id(buffer),
	    kind >= 0 && kind < (int)(sizeof(kinds) / sizeof(kinds[0])) ? kinds[kind] : "?");
	for (unsigned i = 0; i < 2; i++) {
		if (ends[i] == nil) {
			continue;
		}
		alioth_census_add(line, sizeof(line), &used, "%s", i == 0 ? " from " : " into ");
		if ([ends[i] respondsToSelector:@selector(pixelFormat)]) {
			alioth_trace_texture(line, sizeof(line), &used, ends[i]);
		} else {
			alioth_census_add(line, sizeof(line), &used, "buffer #%06x of %lu bytes",
			    alioth_trace_id(ends[i]), [ends[i] respondsToSelector:@selector(length)] ?
			    (unsigned long)[ends[i] length] : 0ul);
		}
	}
	alioth_trace_say(NO, "%s", line);
}

/* a frame begins (alioth_trace_lock held): its file opened, its legend said; from now on every draw says itself */
static void
alioth_trace_begin(BOOL by_present, uint64_t now)
{
	char path[1100];
	int out;

	alioth_trace.by_present = by_present;
	alioth_trace.buffers = 0;
	alioth_trace.began = now;
	alioth_trace.passes = alioth_trace.draws = alioth_trace.dispatches = alioth_trace.blits = 0;
	__atomic_store_n(&alioth_trace.lines, 0, __ATOMIC_RELAXED);
	alioth_trace.frames++;
	snprintf(path, sizeof(path), "%sdrawtrace-%d-%u.txt", alioth_trace_dir, (int)getpid(), alioth_trace.frames);
	out = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
	os_unfair_lock_lock(&alioth_trace_out_lock);
	alioth_trace.out = out;
	os_unfair_lock_unlock(&alioth_trace_out_lock);
	alioth_trace_say(YES, "frame %u of %s begins (%s), %s; a copy in %s", alioth_trace.frames, getprogname(),
	    alioth_trace.pending == TRACE_TIMED ? "the time after the first command buffer" : "hk-draw-trace appeared",
	    by_present ? "from this present to the next" : "the next 8 command buffers (no present seen)",
	    out >= 0 ? path : "no file (it could not be made)");
	alioth_trace_say(YES, "legend: MTLPixelFormat numbers; load 0 dontcare 1 load 2 clear; store 0 dontcare "
	    "1 store 2 resolve 3 store+resolve 4 unknown; primitive 0 point 1 line 2 line strip 3 triangle 4 triangle "
	    "strip; cull 0 none 1 front 2 back; compare 0 never 1 less 2 equal 3 lessequal 4 greater 5 notequal "
	    "6 greaterequal 7 always");
	alioth_trace_say(YES, "legend: depth/stencil state \"depth C[ w], front|back stencil C SF/DF/PASS rRM wWM\" "
	    "-- operations 0 keep 1 zero 2 replace 3 incr-clamp 4 decr-clamp 5 invert 6 incr-wrap 7 decr-wrap; blend "
	    "\"rgb SRC/DST op O alpha SRC/DST op O\" MTLBlendFactor / MTLBlendOperation numbers; mask "
	    "MTLColorWriteMask (8 red 4 green 2 blue 1 alpha); P.D = pass P's draw D of this frame");
	alioth_trace.pending = 0;
	__atomic_store_n(&alioth_trace_live, 1, __ATOMIC_RELEASE);
}

/* ... and ends (alioth_trace_lock held) */
static void
alioth_trace_end(const char *why)
{
	unsigned lines = __atomic_load_n(&alioth_trace.lines, __ATOMIC_RELAXED);

	__atomic_store_n(&alioth_trace_live, 0, __ATOMIC_RELEASE);
	alioth_trace_say(YES, "frame %u ends (%s): %u render passes, %u draws, %u dispatches, %u blits; %u command "
	    "buffers committed in it%s", alioth_trace.frames, why, alioth_trace.passes, alioth_trace.draws,
	    alioth_trace.dispatches, alioth_trace.blits, alioth_trace.buffers,
	    lines > ALIOTH_TRACE_LINES ? "; lines past the limit were not said" : "");
	os_unfair_lock_lock(&alioth_trace_out_lock);
	if (alioth_trace.out >= 0) {
		close(alioth_trace.out);
	}
	alioth_trace.out = -1;
	os_unfair_lock_unlock(&alioth_trace_out_lock);
}

/* the trigger file there? Taken away when it is (so making it again asks again); one that cannot be taken away (made
 * by another user) asks once, and again only when it is made anew */
static BOOL
alioth_trace_file_seen(void)
{
	struct stat st;

	if (stat(alioth_trace_file, &st) != 0) {
		alioth_trace.seen_ino = 0;
		return NO;
	}
	if (unlink(alioth_trace_file) == 0) {
		return YES;
	}
	if (st.st_ino == alioth_trace.seen_ino && st.st_mtime == alioth_trace.seen_mtime) {
		return NO;
	}
	alioth_trace.seen_ino = st.st_ino;
	alioth_trace.seen_mtime = st.st_mtime;
	return YES;
}

/* -commit's part (the boot-arg on): the first command buffer's time; a frame asked for (the time, the file looked for
 * once a second) begun here when no present comes; one that counts command buffers ended at the 8th */
static void
alioth_trace_commit(id buffer)
{
	uint64_t now = mach_absolute_time();

	os_unfair_lock_lock(&alioth_trace_lock);
	if (alioth_trace.first == 0) {
		alioth_trace.first = now;
		alioth_trace.due = alioth_trace_seconds != 0 ? now + alioth_trace_seconds * alioth_trace_second : 0;
		alioth_trace.next_look = now;
	}
	if (__atomic_load_n(&alioth_trace_live, __ATOMIC_RELAXED)) {
		alioth_trace.buffers++;
		alioth_trace_say(NO, "command buffer #%06x committed (%u in this frame)", alioth_trace_id(buffer),
		    alioth_trace.buffers);
		if (!alioth_trace.by_present && alioth_trace.buffers >= 8) {
			alioth_trace_end("8 command buffers");
		} else if (alioth_trace.by_present && now - alioth_trace.began > 4 * alioth_trace_second) {
			alioth_trace_end("no present in 4 s");
		}
		os_unfair_lock_unlock(&alioth_trace_lock);
		return;
	}
	if (alioth_trace.pending == 0 && alioth_trace.due != 0 && !alioth_trace.timed_done && now >= alioth_trace.due) {
		alioth_trace.pending = TRACE_TIMED;
		alioth_trace.timed_done = YES;
		alioth_trace.pending_since = now;
	}
	if (alioth_trace.pending == 0 && now >= alioth_trace.next_look) {
		alioth_trace.next_look = now + alioth_trace_second;
		if (alioth_trace_file_seen()) {
			alioth_trace.pending = TRACE_FILE;
			alioth_trace.pending_since = now;
		}
	}
	/* (a process that presents begins at its next present; one that has not presented, or not for 2 s, here) */
	if (alioth_trace.pending != 0 && (alioth_trace.presents == 0 || now - alioth_trace.pending_since >
	    2 * alioth_trace_second)) {
		alioth_trace_begin(NO, now);
	}
	os_unfair_lock_unlock(&alioth_trace_lock);
}

/* a command buffer's -presentDrawable: (the hooks below): a frame asked for begins, one being said ends */
static void
alioth_trace_present(id buffer)
{
	uint64_t now = mach_absolute_time();

	os_unfair_lock_lock(&alioth_trace_lock);
	alioth_trace.presents++;
	if (__atomic_load_n(&alioth_trace_live, __ATOMIC_RELAXED)) {
		alioth_trace_say(YES, "present, in command buffer #%06x", alioth_trace_id(buffer));
		alioth_trace_end(alioth_trace.by_present ? "at the next present" : "at a present");
	} else if (alioth_trace.pending != 0) {
		alioth_trace_begin(YES, now);
		alioth_trace_say(YES, "present, in command buffer #%06x (the frame's start)", alioth_trace_id(buffer));
	}
	os_unfair_lock_unlock(&alioth_trace_lock);
}

/* _MTLCommandBuffer's three presents, each told to the trace first and then run as Metal has them: added to
 * AliothMetalCommandBuffer (which has none of its own) only with the boot-arg on, so without it nothing is in the
 * way */
static void (*alioth_trace_super_present)(id, SEL, id);
static void (*alioth_trace_super_present_at)(id, SEL, id, CFTimeInterval);
static void (*alioth_trace_super_present_after)(id, SEL, id, CFTimeInterval);

static void
alioth_trace_present_hook(id self, SEL cmd, id drawable)
{
	if (alioth_trace_presenting++ == 0) {
		alioth_trace_present(self);
	}
	alioth_trace_super_present(self, cmd, drawable);
	alioth_trace_presenting--;
}

static void
alioth_trace_present_at_hook(id self, SEL cmd, id drawable, CFTimeInterval time)
{
	if (alioth_trace_presenting++ == 0) {
		alioth_trace_present(self);
	}
	alioth_trace_super_present_at(self, cmd, drawable, time);
	alioth_trace_presenting--;
}

static void
alioth_trace_present_after_hook(id self, SEL cmd, id drawable, CFTimeInterval duration)
{
	if (alioth_trace_presenting++ == 0) {
		alioth_trace_present(self);
	}
	alioth_trace_super_present_after(self, cmd, drawable, duration);
	alioth_trace_presenting--;
}

static unsigned
alioth_trace_hooks(void)
{
	Class mine = objc_getClass("AliothMetalCommandBuffer");
	Class base = mine != Nil ? class_getSuperclass(mine) : Nil;
	const char *names[3] = { "presentDrawable:", "presentDrawable:atTime:",
	    "presentDrawable:afterMinimumDuration:" };
	IMP hooks[3] = { (IMP)alioth_trace_present_hook, (IMP)alioth_trace_present_at_hook,
	    (IMP)alioth_trace_present_after_hook };
	void **supers[3] = { (void **)&alioth_trace_super_present, (void **)&alioth_trace_super_present_at,
	    (void **)&alioth_trace_super_present_after };
	unsigned hooked = 0;

	for (unsigned i = 0; base != Nil && i < 3; i++) {
		SEL sel = sel_registerName(names[i]);
		Method m = class_getInstanceMethod(base, sel);

		if (m == NULL) {
			continue;
		}
		*supers[i] = (void *)method_getImplementation(m);
		if (class_addMethod(mine, sel, hooks[i], method_getTypeEncoding(m))) {
			hooked++;
		}
	}
	return hooked;
}

/* metal_draw_trace_procs=NAME[,NAME...]: whether this process is one to trace -- its name (getprogname) contains one
 * of the NAMEs, as hakios.drm.c's hkdrm_rd=NAME picks its processes; without it every Metal process is, and the other
 * Metal apps of a boot (a Flutter app's frame is hundreds of lines too) then share the console with the one asked
 * about */
static BOOL
alioth_trace_proc_named(const char *args)
{
	const char *at, *me = getprogname();
	char names[256];
	size_t n;

	for (at = args; (at = strstr(at, "metal_draw_trace_procs=")) != NULL; at++) {
		if (at == args || at[-1] == ' ') {
			break;
		}
	}
	if (at == NULL) {
		return YES;
	}
	at += strlen("metal_draw_trace_procs=");
	n = MIN(strcspn(at, " "), sizeof(names) - 1);
	memcpy(names, at, n);
	names[n] = '\0';
	for (char *rest = NULL, *name = strtok_r(names, ",", &rest); name != NULL; name = strtok_r(NULL, ",", &rest)) {
		if (*name != '\0' && me != NULL && strstr(me, name) != NULL) {
			return YES;
		}
	}
	return NO;
}

/* at the library's load (mesa_available), with the boot-args: metal_draw_trace=N (seconds, 1-86400) or =file */
static void
alioth_trace_setup(const char *args)
{
	const char *at, *tmp = getenv("TMPDIR");
	char *end = NULL;
	unsigned long n = 0;
	size_t len;
	int mode;

	for (at = args; (at = strstr(at, "metal_draw_trace=")) != NULL; at++) {
		if (at == args || at[-1] == ' ') {
			break;
		}
	}
	if (at == NULL) {
		return;
	}
	at += strlen("metal_draw_trace=");
	if (strncmp(at, "file", 4) == 0 && (at[4] == '\0' || at[4] == ' ')) {
		mode = TRACE_FILE;
	} else if ((n = strtoul(at, &end, 10)) != 0 && end != at && (*end == '\0' || *end == ' ')) {
		mode = TRACE_TIMED;
		alioth_trace_seconds = (unsigned)MIN(n, 86400ul);
	} else {
		rw_print("metal_draw_trace=%.*s: not a number of seconds (1-86400) or \"file\": no trace\n",
		    (int)MIN(strcspn(at, " "), (size_t)16), at);
		return;
	}
	if (!alioth_trace_proc_named(args)) {
		return;         /* (not one of metal_draw_trace_procs=: nothing armed, nothing said) */
	}
	alioth_trace_mode = mode;
	if (tmp != NULL && tmp[0] != '\0') {
		strlcpy(alioth_trace_dir, tmp, sizeof(alioth_trace_dir));
	} else if ((len = confstr(_CS_DARWIN_USER_TEMP_DIR, alioth_trace_dir, sizeof(alioth_trace_dir))) == 0 ||
	    len > sizeof(alioth_trace_dir)) {
		strlcpy(alioth_trace_dir, "/tmp/", sizeof(alioth_trace_dir));
	}
	len = strlen(alioth_trace_dir);
	if (len != 0 && alioth_trace_dir[len - 1] != '/' && len + 1 < sizeof(alioth_trace_dir)) {
		alioth_trace_dir[len] = '/';
		alioth_trace_dir[len + 1] = '\0';
	}
	snprintf(alioth_trace_file, sizeof(alioth_trace_file), "%shk-draw-trace", alioth_trace_dir);

	mach_timebase_info_data_t tb;

	mach_timebase_info(&tb);
	alioth_trace_second = tb.numer != 0 ? 1000000000ull * tb.denom / tb.numer : 24000000ull;
	unsigned hooked = alioth_trace_hooks();

	if (alioth_trace_mode == TRACE_TIMED) {
		rw_print("metal_draw_trace=%u: one frame's draws as \"draw trace:\" lines %u s after the first command "
		    "buffer, and the next frame whenever %s appears (presents hooked: %u of 3)\n", alioth_trace_seconds,
		    alioth_trace_seconds, alioth_trace_file, hooked);
	} else {
		rw_print("metal_draw_trace=file: the next frame's draws as \"draw trace:\" lines whenever %s appears "
		    "(presents hooked: %u of 3)\n", alioth_trace_file, hooked);
	}
}

static id
alioth_next_drawable(id layer, SEL selector)
{
	uint64_t t0 = mach_absolute_time();
	id drawable = alioth_next_drawable_imp(layer, selector);

	alioth_stat(ST_DRAWABLE, t0);
	return drawable;
}

/*
 * (2026-12-13, S2.4) with metal_stats=1: what METAL ITSELF spends making a function before this driver sees it -- the
 * 12-13 breakdown of the compositor's long frames (ca_frames=1) found 90 % of a 500-690 ms frame outside the driver's
 * own work, at the first opening of a screen (Control Center), where CoreAnimation asks for new variants of its
 * shaders through function constants. -[_MTLLibrary newFunctionWithName:(constantValues:error:)],
 * -newFunctionWithDescriptor:error: and -[_MTLFunction bitcodeData] timed (counts for ca_frames=1's long-frame line);
 * one that takes over 20 ms is said with its name (at most 40 lines).
 * (2026-12-14, S2.5) The same swaps carry metal_fnconst_fold (below); without metal_stats=1 nothing is timed.
 */
static id (*alioth_fn_plain_imp)(id, SEL, NSString *);
static id (*alioth_fn_values_imp)(id, SEL, NSString *, id, NSError **);
static id (*alioth_fn_desc_imp)(id, SEL, id, NSError **);
static id (*alioth_bitcode_imp)(id, SEL);
static unsigned alioth_fn_said;

static void
alioth_fn_took(const char *how, NSString *name, uint64_t began, unsigned count, unsigned time)
{
	uint64_t took = mach_absolute_time() - began;

	if (!alioth_stats_on) {         /* (S2.5: the swaps are there for metal_fnconst_fold alone) */
		return;
	}
	alioth_frame_count(count, 1);
	alioth_frame_count(time, took);
	if (alioth_ms(took) > 20.0 && alioth_fn_said < 40) {
		alioth_fn_said++;
		rw_print("metal_stats: Metal's %s took %.1f ms (%s)\n", how, alioth_ms(took),
		         name != nil ? [[name description] UTF8String] : "?");
	}
}

static id
alioth_fn_plain(id self, SEL _cmd, NSString *name)
{
	uint64_t began = mach_absolute_time();
	id made = alioth_fn_plain_imp(self, _cmd, name);

	alioth_fn_took("-newFunctionWithName:", name, began, FC_FUNCTIONS, FC_FUNCTION_T);
	return made;
}

/*
 * (2026-12-14, S2.5) boot-arg metal_fnconst_fold=1: FUNCTION CONSTANTS FOLDED IN THIS DRIVER'S OWN TRANSLATION, Metal's
 * specialisation request skipped. CoreAnimation's compositor on Metal asks for its shader variants with
 * -newFunctionWithDescriptor:error: and function constants (MetalContext::load_shader_function: a descriptor with a
 * name and constant values, nothing else); Metal makes each one with a synchronous XPC request to MTLCompilerService on
 * the render thread -- 21-52 ms each on this phone, most of the compositor's long frames at a screen's first opening
 * (12-13/14) -- and throws its cache of them away at every boot for a com.apple.* program (work notes
 * metal-fnconst-1214). What that request makes only ever reaches this driver's own pipelines, which translate AIR
 * themselves. So the variant is answered HERE with an AliothFoldedFunction: Metal's BASE function -- -newFunctionWithName:
 * on the same library, which Metal keeps one of per name and hands out again, so it is wrapped and never tagged -- with
 * the values the caller set, read with -[MTLFunctionConstantValuesInternal constantValueWithFunctionConstant:] (20F66
 * 0x181a99568: the value's bytes, or NULL when it is not set or set with another type) for each constant of the base's
 * functionConstantsDictionary. A pipeline made with one hands its values to the compiler library (rwa_render_create_fc /
 * rwa_compute_create_fc), which folds them in its own translation; an optional constant left unset stays undefined
 * (air.is_function_constant_defined false), as Metal's specialisation leaves it. The descriptor form wraps a function
 * that has no constants too -- Metal sends that one to MTLCompilerService as well (0x181a287a0 has no shortcut); the
 * -newFunctionWithName:constantValues:error: form answers it with the base function, as Metal's own does (0x181a281f8).
 *
 * Metal's own path -- the original method -- whenever this cannot: the library not on this driver's device; a
 * descriptor asking for more than a name and values (a specialised name, options, binary archives, private functions,
 * plugin data, pipeline options); no base function; one that is not a vertex, fragment or kernel function; values that
 * cannot be read; a required constant unset; a type not folded (matrices, 3- and 4-wide 32-bit vectors; any vector
 * unless metal_fnconst_fold=2). And at the pipeline: a stage the library refuses to translate with the values is made
 * from Metal's own specialisation instead, asked for then, once a fold. Each reason said once; everything counted in
 * metal_stats=1's window ("stats: fnconst:"); the first 24 folds said each. Off by default; nothing changes without it.
 *
 * metal_fnconst_fold=2 folds vectors of up to 8 bytes too (CoreAnimation's fc_color_opcodes%d is a uchar3), in the
 * packing air_to_nir.c reads -- component i at bit i x its width, the memcpy of the value -- which nothing has measured
 * yet (air_to_nir.c says so).
 *
 * (2026-12-14, the phone at 01:27 with =2: icons left out, colours wrong.) The library translated the fold's BASE
 * module with the values but kept every argument and varying the values gate off -- CoreAnimation's uber shaders gate
 * most of theirs -- so fixed_vert_lph_spc read buffers 3 and 4 nobody bound (its draws left out) and put its varyings
 * in slots Metal's own fragment stage (a refused fold's) did not read. It now translates the module as Metal's
 * specialisation leaves it (nir_air.h air_to_nir_options.specialize), checks the two stages' varyings against each
 * other (air_metal.c varyings_agree; a disagreement is a refusal, so Metal's own), and a fold refused once goes to
 * Metal's own straight away after. The first 24 folds are said with their values by name.
 */
static unsigned alioth_fold_mode;       /* 0 off, 1 scalar constants, 2 vectors of up to 8 bytes too */
static Class alioth_folded_class;
/* folds: functions, of them with no constants, constants set, left undefined, their time; pipelines made with folded
 * constants; stages the library refused with them, the time asking Metal for its own then */
enum { FF_FUNCTIONS, FF_NONE, FF_SET, FF_UNDEFINED, FF_T, FF_PIPELINES, FF_REFUSED, FF_APPLE_T, FF_N };
/* Metal's own path taken at the function, by reason */
enum { FB_DEVICE, FB_DESCRIPTOR, FB_BASE, FB_KIND, FB_VALUES, FB_REQUIRED, FB_TYPE, FB_VECTOR, FB_N };
static uint64_t alioth_fold_counts[FF_N], alioth_fold_backs[FB_N];
static unsigned alioth_fold_said;
static const char *const alioth_fold_reasons[FB_N] = {
	"the library's device is not this driver's",
	"the descriptor asks for more than a name and constant values",
	"no base function of that name",
	"not a vertex, fragment or kernel function",
	"the constant values cannot be read",
	"a required constant is not set",
	"a constant of a type not folded",
	"a vector constant (metal_fnconst_fold=2 folds those of up to 8 bytes)",
};

static void
alioth_fold_back(unsigned reason, NSString *name, const char *detail)
{
	static bool said[FB_N];

	__atomic_fetch_add(&alioth_fold_backs[reason], 1, __ATOMIC_RELAXED);
	if (!__atomic_exchange_n(&said[reason], true, __ATOMIC_RELAXED)) {
		rw_print("metal_fnconst_fold: %s made by Metal's own path -- %s%s%s (said once for this reason; metal_stats=1 "
		         "counts them)\n", name != nil ? [[name description] UTF8String] : "a function", alioth_fold_reasons[reason],
		         detail != NULL ? ": " : "", detail != NULL ? detail : "");
	}
}

/* the bytes of a constant of MTLDataType `type`, and whether it is a vector; 0 for a type not folded */
static unsigned
alioth_fold_size(NSUInteger type, BOOL *vector)
{
	*vector = NO;
	switch (type) {
	case MTLDataTypeBool: case MTLDataTypeChar: case MTLDataTypeUChar:
		return 1;
	case MTLDataTypeShort: case MTLDataTypeUShort: case MTLDataTypeHalf:
		return 2;
	case MTLDataTypeInt: case MTLDataTypeUInt: case MTLDataTypeFloat:
		return 4;
	case 81: case 85:               /* MTLDataTypeLong, MTLDataTypeULong (iOS 16) */
		return 8;
	}
	*vector = YES;
	switch (type) {
	case MTLDataTypeBool2: case MTLDataTypeChar2: case MTLDataTypeUChar2:
		return 2;
	case MTLDataTypeBool3: case MTLDataTypeChar3: case MTLDataTypeUChar3:
		return 3;
	case MTLDataTypeBool4: case MTLDataTypeChar4: case MTLDataTypeUChar4:
	case MTLDataTypeShort2: case MTLDataTypeUShort2: case MTLDataTypeHalf2:
		return 4;
	case MTLDataTypeShort3: case MTLDataTypeUShort3: case MTLDataTypeHalf3:
		return 6;
	case MTLDataTypeShort4: case MTLDataTypeUShort4: case MTLDataTypeHalf4:
	case MTLDataTypeInt2: case MTLDataTypeUInt2: case MTLDataTypeFloat2:
		return 8;
	}
	return 0;
}

/* a collection's count; 1 for an object that is not one (something there, not understood), 0 for nil */
static NSUInteger
alioth_fold_count(id collection)
{
	if (collection == nil) {
		return 0;
	}
	return [collection respondsToSelector:@selector(count)] ? ((NSUInteger (*)(id, SEL))objc_msgSend)(collection,
	    @selector(count)) : 1;
}

/* what a descriptor asks for beyond a name and constant values, or NULL (the private ones asked only if answered) */
static const char *
alioth_fold_descriptor_more(id descriptor)
{
	SEL sel;

	if ([descriptor respondsToSelector:(sel = @selector(specializedName))] &&
	    ((id (*)(id, SEL))objc_msgSend)(descriptor, sel) != nil) {
		return "a specialised name";
	}
	if ([descriptor respondsToSelector:(sel = @selector(options))] &&
	    ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel) != 0) {
		return "options";
	}
	if ([descriptor respondsToSelector:(sel = @selector(binaryArchives))] &&
	    alioth_fold_count(((id (*)(id, SEL))objc_msgSend)(descriptor, sel)) != 0) {
		return "binary archives";
	}
	/* (an empty NSArray by default: -[MTLFunctionDescriptor init], 20F66 0x181a40f30) */
	if ([descriptor respondsToSelector:(sel = sel_registerName("privateFunctions"))] &&
	    alioth_fold_count(((id (*)(id, SEL))objc_msgSend)(descriptor, sel)) != 0) {
		return "private functions";
	}
	if ([descriptor respondsToSelector:(sel = sel_registerName("pluginData"))] &&
	    ((id (*)(id, SEL))objc_msgSend)(descriptor, sel) != nil) {
		return "plugin data";
	}
	if ([descriptor respondsToSelector:(sel = sel_registerName("pipelineOptions"))] &&
	    ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel) != 0) {
		return "pipeline options";
	}
	if ([descriptor respondsToSelector:(sel = sel_registerName("applyFunctionConstants"))] &&
	    !((BOOL (*)(id, SEL))objc_msgSend)(descriptor, sel)) {
		return "applyFunctionConstants NO";
	}
	return NULL;
}

/*
 * A fold: Metal's base function and the values set, answering as the base function for everything but these: its
 * label (CoreAnimation labels each variant: the base is shared), its identity (-hash, -isEqual:: a variant of its own),
 * and what the pipelines here ask of it (-aliothConstants, -aliothAppleFunction). Everything else goes to the base
 * function (-forwardingTargetForSelector:), including -bitcodeData (the base's, unspecialised: the library folds the
 * values in) and -isKindOfClass: / -conformsToProtocol: (Metal's descriptor setters check MTLFunction). No ARC here.
 */
@interface AliothFoldedFunction : NSProxy {
@public
	id<MTLFunction> _base;          /* Metal's base function, retained (+1 from -newFunctionWithName:) */
	id _library;                    /* retained: Metal's own specialisation, should a pipeline refuse the fold */
	id _descriptor;                 /* a copy of the caller's descriptor (-newFunctionWithDescriptor:error:), or */
	NSString *_name;                /* ... the name and */
	id _values;                     /* ... a copy of the values (-newFunctionWithName:constantValues:error:) */
	NSString *_label;
	struct rwa_constant *_constants;        /* malloc'd; the constants set, as the library takes them */
	unsigned _count, _undefined;
	id _apple;                      /* Metal's own specialisation, once asked for (retained) */
	BOOL _asked;
	BOOL _refused;                  /* (12-14) a pipeline's library refused the fold: Metal's own from then on */
	os_unfair_lock _lock;
}
- (id)aliothAppleFunction;
@end

@implementation AliothFoldedFunction

- (void)dealloc
{
	[_base release];
	[_library release];
	[_descriptor release];
	[_name release];
	[_values release];
	[_label release];
	[_apple release];
	hm_free(_constants);
	[super dealloc];
}

- (id)forwardingTargetForSelector:(SEL)selector
{
	(void)selector;
	return _base;
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector
{
	return [(id)_base methodSignatureForSelector:selector];
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	[invocation invokeWithTarget:_base];
}

- (BOOL)respondsToSelector:(SEL)selector
{
	return class_respondsToSelector(object_getClass(self), selector) || [(id)_base respondsToSelector:selector];
}

- (BOOL)isKindOfClass:(Class)cls
{
	return [(id)_base isKindOfClass:cls];
}

- (BOOL)isMemberOfClass:(Class)cls
{
	return [(id)_base isMemberOfClass:cls];
}

- (BOOL)conformsToProtocol:(Protocol *)protocol
{
	return [(id)_base conformsToProtocol:protocol];
}

- (NSUInteger)hash
{
	return (NSUInteger)(uintptr_t)self >> 4;
}

- (BOOL)isEqual:(id)other
{
	return other == self;
}

- (NSString *)name
{
	return [_base name];
}

- (MTLFunctionType)functionType
{
	return [_base functionType];
}

- (id)device
{
	return [_base device];
}

- (NSString *)label
{
	return _label;
}

- (void)setLabel:(NSString *)label
{
	NSString *was = _label;

	_label = [label copy];
	[was release];
}

- (NSString *)description
{
	return [NSString stringWithFormat:@"<AliothFoldedFunction %p: %@, %u constants set, %u undefined, over %p>", self,
	    [_base name], _count, _undefined, _base];
}

- (NSString *)debugDescription
{
	return [self description];
}

/* Metal's own specialisation of this variant, the first time a pipeline's library refuses the fold; kept */
- (id)aliothAppleFunction
{
	os_unfair_lock_lock(&_lock);
	if (!_asked) {
		NSError *error = nil;
		uint64_t began = mach_absolute_time();

		_asked = YES;
		if (_descriptor != nil && alioth_fn_desc_imp != NULL) {
			_apple = alioth_fn_desc_imp(_library, sel_registerName("newFunctionWithDescriptor:error:"), _descriptor,
			    &error);
		} else if (_descriptor == nil && alioth_fn_values_imp != NULL) {
			_apple = alioth_fn_values_imp(_library, sel_registerName("newFunctionWithName:constantValues:error:"), _name,
			    _values, &error);
		}
		__atomic_fetch_add(&alioth_fold_counts[FF_APPLE_T], mach_absolute_time() - began, __ATOMIC_RELAXED);
		alioth_fn_took("specialisation (a fold refused)", [_base name], began, FC_FUNCTIONS, FC_FUNCTION_T);
		if (_apple == nil) {
			rw_print("metal_fnconst_fold: Metal's own specialisation of %s failed too: %s\n", [[_base name] UTF8String],
			         error != nil ? [[error description] UTF8String] : "no error given");
		}
	}
	os_unfair_lock_unlock(&_lock);
	return _apple;
}

@end

/* -newFunctionWithDescriptor:error: (descriptor) or -newFunctionWithName:constantValues:error: (name, values) folded:
 * a fold, retained, or the base function (that form, no constants), or nil -- Metal's own path then (the reason said) */
static id
alioth_fold(id library, id descriptor, NSString *name, id values)
{
	static Class device_class;
	static SEL value_of;
	uint64_t began = mach_absolute_time();
	char what[200];

	if (device_class == Nil) {
		device_class = objc_getClass("AliothMetalDevice");
		value_of = sel_registerName("constantValueWithFunctionConstant:");
	}
	id device = [library respondsToSelector:@selector(device)] ?
	    ((id (*)(id, SEL))objc_msgSend)(library, @selector(device)) : nil;

	if (device_class == Nil || ![device isKindOfClass:device_class]) {
		alioth_fold_back(FB_DEVICE, name, NULL);
		return nil;
	}
	if (descriptor != nil) {
		const char *more;

		if (![descriptor respondsToSelector:@selector(name)] || ![descriptor respondsToSelector:@selector(constantValues)]) {
			alioth_fold_back(FB_DESCRIPTOR, nil, class_getName(object_getClass(descriptor)));
			return nil;
		}
		name = [(MTLFunctionDescriptor *)descriptor name];
		if ((more = alioth_fold_descriptor_more(descriptor)) != NULL) {
			alioth_fold_back(FB_DESCRIPTOR, name, more);
			return nil;
		}
		values = [(MTLFunctionDescriptor *)descriptor constantValues];
	}
	if (name == nil) {
		alioth_fold_back(FB_BASE, nil, "no name");
		return nil;
	}

	SEL plain = sel_registerName("newFunctionWithName:");
	id<MTLFunction> base = alioth_fn_plain_imp != NULL ? alioth_fn_plain_imp(library, plain, name) :
	    ((id (*)(id, SEL, NSString *))objc_msgSend)(library, plain, name);

	if (base == nil) {
		alioth_fold_back(FB_BASE, name, NULL);
		return nil;
	}
	MTLFunctionType kind = [base functionType];

	if (kind != MTLFunctionTypeVertex && kind != MTLFunctionTypeFragment && kind != MTLFunctionTypeKernel) {
		snprintf(what, sizeof(what), "MTLFunctionType %lu", (unsigned long)kind);
		[base release];
		alioth_fold_back(FB_KIND, name, what);
		return nil;
	}
	NSDictionary *declared = [base functionConstantsDictionary];
	NSUInteger declared_count = [declared count];

	if (declared_count == 0 && descriptor == nil) {
		return base;    /* (Metal's own answer in that form: the base function, +1) */
	}
	if (declared_count != 0 && values != nil && ![values respondsToSelector:value_of]) {
		[base release];
		alioth_fold_back(FB_VALUES, name, class_getName(object_getClass(values)));
		return nil;
	}

	struct rwa_constant *set = hm_calloc(2886, declared_count != 0 ? declared_count : 1, sizeof(*set));
	unsigned count = 0, undefined = 0;
	/* (2026-12-14) the values as folded, by name, for the first folds' lines: what the next phone run must show */
	BOOL say_values = __atomic_load_n(&alioth_fold_said, __ATOMIC_RELAXED) < 24;
	char listed[2400] = "";
	size_t used = 0;

	if (set == NULL) {
		[base release];
		alioth_fold_back(FB_VALUES, name, "out of memory");
		return nil;
	}
	for (MTLFunctionConstant *c in [declared objectEnumerator]) {
		const void *bytes = values != nil ? ((const void *(*)(id, SEL, id))objc_msgSend)(values, value_of, c) : NULL;
		BOOL vector;
		unsigned size = alioth_fold_size((NSUInteger)[c type], &vector);
		uint64_t bits = 0;

		if (bytes == NULL) {
			/* not set (or set with another type, which Metal's own path refuses by name) */
			if ([c required]) {
				snprintf(what, sizeof(what), "%s (index %lu)", [[c name] UTF8String], (unsigned long)[c index]);
				hm_free(set);
				[base release];
				alioth_fold_back(FB_REQUIRED, name, what);
				return nil;
			}
			undefined++;
			if (say_values && used < sizeof(listed)) {
				used += (size_t)snprintf(listed + used, sizeof(listed) - used, " %s[%lu]=undef", [[c name] UTF8String],
				    (unsigned long)[c index]);
			}
			continue;
		}
		if (size == 0 || (vector && alioth_fold_mode < 2)) {
			snprintf(what, sizeof(what), "%s, MTLDataType %lu", [[c name] UTF8String], (unsigned long)[c type]);
			hm_free(set);
			[base release];
			alioth_fold_back(size == 0 ? FB_TYPE : FB_VECTOR, name, what);
			return nil;
		}
		memcpy(&bits, bytes, size);
		set[count].index = (unsigned)[c index];
		set[count].bits = bits;
		count++;
		if (say_values && used < sizeof(listed)) {
			char v[40];

			if ((NSUInteger)[c type] == MTLDataTypeFloat) {
				float f;

				memcpy(&f, bytes, sizeof(f));
				snprintf(v, sizeof(v), "%g", (double)f);
			} else if (vector) {
				snprintf(v, sizeof(v), "0x%0*llx", (int)size * 2, (unsigned long long)bits);   /* (component 0 lowest) */
			} else {
				snprintf(v, sizeof(v), "%llu", (unsigned long long)bits);
			}
			used += (size_t)snprintf(listed + used, sizeof(listed) - used, " %s[%lu]=%s", [[c name] UTF8String],
			    (unsigned long)[c index], v);
		}
	}

	AliothFoldedFunction *fold = [AliothFoldedFunction alloc];

	fold->_base = base;
	fold->_library = [library retain];
	fold->_descriptor = [descriptor copy];
	fold->_name = descriptor == nil ? [name copy] : nil;
	fold->_values = descriptor == nil ? [values copy] : nil;
	fold->_constants = set;
	fold->_count = count;
	fold->_undefined = undefined;
	fold->_lock = OS_UNFAIR_LOCK_INIT;

	uint64_t took = mach_absolute_time() - began;

	__atomic_fetch_add(&alioth_fold_counts[FF_FUNCTIONS], 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&alioth_fold_counts[FF_NONE], declared_count == 0 ? 1 : 0, __ATOMIC_RELAXED);
	__atomic_fetch_add(&alioth_fold_counts[FF_SET], count, __ATOMIC_RELAXED);
	__atomic_fetch_add(&alioth_fold_counts[FF_UNDEFINED], undefined, __ATOMIC_RELAXED);
	__atomic_fetch_add(&alioth_fold_counts[FF_T], took, __ATOMIC_RELAXED);
	unsigned nth = __atomic_fetch_add(&alioth_fold_said, 1, __ATOMIC_RELAXED);

	used = MIN(used, sizeof(listed) - 1);   /* (snprintf counts what did not fit) */
	if (nth < 24) {
		rw_print("metal_fnconst_fold: %s made here (fold %u, %p), Metal's request skipped -- %u constant%s set, %u left "
		         "undefined, of %lu (%.2f ms)\n", [name UTF8String], nth + 1, (void *)fold, count, count == 1 ? "" : "s",
		         undefined, (unsigned long)declared_count, alioth_ms(took));
		/* the values, name[index]=value, in pieces a console line holds */
		for (size_t at = 0, piece = 1; say_values && at < used; piece++) {
			size_t n = MIN(used - at, (size_t)760);

			while (at + n < used && n > 0 && listed[at + n] != ' ') {
				n--;            /* (cut at a space) */
			}
			if (n == 0) {
				n = MIN(used - at, (size_t)760);
			}
			rw_print("metal_fnconst_fold: fold %u values %zu:%.*s\n", nth + 1, piece, (int)n, listed + at);
			at += n;
		}
	}
	return fold;
}

static NSData *alioth_fold_apple_bitcode(AliothFoldedFunction *fold);

/* a pipeline's function: whether it is a fold, and then its constants as the library takes them. (12-14) A fold the
 * library refused once is not tried again: NO, and *air (the base's bitcode) becomes Metal's own specialisation's --
 * nil when that failed too */
static BOOL
alioth_folded(id function, struct rwa_stage_constants *out, NSData **air)
{
	memset(out, 0, sizeof(*out));
	if (function == nil || alioth_folded_class == Nil || object_getClass(function) != alioth_folded_class) {
		return NO;
	}
	AliothFoldedFunction *fold = function;

	if (__atomic_load_n(&fold->_refused, __ATOMIC_RELAXED)) {
		*air = alioth_fold_apple_bitcode(fold);
		return NO;
	}
	out->values = fold->_constants;
	out->count = fold->_count;
	return YES;
}

/* a fold's stage the library refused with its constants (`why`): Metal's own specialisation's bitcode instead, or nil */
static NSData *
alioth_fold_refused(id function, const char *why)
{
	static unsigned said;
	AliothFoldedFunction *fold = function;

	__atomic_fetch_add(&alioth_fold_counts[FF_REFUSED], 1, __ATOMIC_RELAXED);
	__atomic_store_n(&fold->_refused, YES, __ATOMIC_RELAXED);     /* (12-14: not tried again, alioth_folded) */
	if (__atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 16) {
		rw_print("metal_fnconst_fold: %s (%p) refused with its folded constants (%s) -- made from Metal's own "
		         "specialisation instead (the first 16 said; metal_stats=1 counts them)\n", [[fold name] UTF8String],
		         (void *)fold, why);
	}
	return alioth_fold_apple_bitcode(fold);
}

/* Metal's own specialisation of a fold's variant (asked for once, -aliothAppleFunction): its bitcode, or nil */
static NSData *
alioth_fold_apple_bitcode(AliothFoldedFunction *fold)
{
	id apple = [fold aliothAppleFunction];

	return apple != nil ? ((NSData *(*)(id, SEL))objc_msgSend)(apple, sel_getUid("bitcodeData")) : nil;
}

/* metal_stats=1's window: "stats: fnconst:", when there is anything to say */
static void
alioth_fold_line(void)
{
	uint64_t c[FF_N], b[FB_N], backs = 0;

	for (unsigned i = 0; i < FF_N; i++) {
		c[i] = __atomic_exchange_n(&alioth_fold_counts[i], 0, __ATOMIC_RELAXED);
	}
	for (unsigned i = 0; i < FB_N; i++) {
		b[i] = __atomic_exchange_n(&alioth_fold_backs[i], 0, __ATOMIC_RELAXED);
		backs += b[i];
	}
	if (alioth_fold_mode == 0 || c[FF_FUNCTIONS] + c[FF_PIPELINES] + c[FF_REFUSED] + backs == 0) {
		return;
	}
	rw_print("stats: fnconst: %llu functions made here, Metal's request skipped (%llu without constants; %llu constants "
	         "set, %llu left undefined), %.3f ms each; %llu pipelines made with folded constants; Metal's own path for %llu "
	         "(device %llu, descriptor %llu, no base %llu, kind %llu, values %llu, required unset %llu, type %llu, vector "
	         "%llu); %llu stages refused with their constants, %.1f ms asking Metal for its own\n",
	         (unsigned long long)c[FF_FUNCTIONS], (unsigned long long)c[FF_NONE], (unsigned long long)c[FF_SET],
	         (unsigned long long)c[FF_UNDEFINED], c[FF_FUNCTIONS] != 0 ? alioth_ms(c[FF_T]) / (double)c[FF_FUNCTIONS] : 0.0,
	         (unsigned long long)c[FF_PIPELINES], (unsigned long long)backs, (unsigned long long)b[FB_DEVICE],
	         (unsigned long long)b[FB_DESCRIPTOR], (unsigned long long)b[FB_BASE], (unsigned long long)b[FB_KIND],
	         (unsigned long long)b[FB_VALUES], (unsigned long long)b[FB_REQUIRED], (unsigned long long)b[FB_TYPE],
	         (unsigned long long)b[FB_VECTOR], (unsigned long long)c[FF_REFUSED], alioth_ms(c[FF_APPLE_T]));
}

/* once, from alioth_stats_setup (when the device is made, before any function of it is asked for): the boot-arg read */
static void
alioth_fold_setup(const char *args)
{
	static const char key[] = "metal_fnconst_fold=";
	const char *at = NULL;
	unsigned mode;

	for (const char *p = strstr(args, key); p != NULL; p = strstr(p + 1, key)) {
		if (p == args || p[-1] == ' ') {
			at = p + sizeof(key) - 1;
		}
	}
	if (at == NULL || at[0] < '1' || at[0] > '2' || (at[1] != '\0' && at[1] != ' ')) {
		return;
	}
	mode = (unsigned)(at[0] - '0');
	if (mesa.render_create_fc == NULL || mesa.compute_create_fc == NULL) {
		rw_print("metal_fnconst_fold=%u: this compiler library has no rwa_render_create_fc / rwa_compute_create_fc -- "
		         "nothing folded, Metal specialises as before\n", mode);
		return;
	}
	mach_timebase_info(&alioth_timebase);
	alioth_folded_class = [AliothFoldedFunction class];
	alioth_fold_mode = mode;
	rw_print("metal_fnconst_fold=%u: function constants folded in this driver's own translation, Metal's specialisation "
	         "request (MTLCompilerService) skipped -- %s\n", mode,
	         mode == 2 ? "scalars, and vectors of up to 8 bytes" : "scalar constants; a function given a vector one goes "
	         "Metal's own way");
}

static id
alioth_fn_values(id self, SEL _cmd, NSString *name, id values, NSError **error)
{
	uint64_t began = mach_absolute_time();
	id made = alioth_fold_mode != 0 ? alioth_fold(self, nil, name, values) : nil;   /* (S2.5) */

	if (made == nil) {
		made = alioth_fn_values_imp(self, _cmd, name, values, error);
	}
	alioth_fn_took("-newFunctionWithName:constantValues:", name, began, FC_FUNCTIONS, FC_FUNCTION_T);
	return made;
}

static id
alioth_fn_desc(id self, SEL _cmd, id descriptor, NSError **error)
{
	uint64_t began = mach_absolute_time();
	id made = alioth_fold_mode != 0 ? alioth_fold(self, descriptor, nil, nil) : nil;        /* (S2.5) */

	if (made == nil) {
		made = alioth_fn_desc_imp(self, _cmd, descriptor, error);
	}
	if (alioth_stats_on) {
		NSString *name = [descriptor respondsToSelector:@selector(name)] ?
		    ((NSString *(*)(id, SEL))objc_msgSend)(descriptor, @selector(name)) : nil;

		alioth_fn_took("-newFunctionWithDescriptor:", name, began, FC_FUNCTIONS, FC_FUNCTION_T);
	}
	return made;
}

static id
alioth_bitcode(id self, SEL _cmd)
{
	uint64_t began = mach_absolute_time();
	id data = alioth_bitcode_imp(self, _cmd);
	NSString *name = [self respondsToSelector:@selector(name)] ? ((NSString *(*)(id, SEL))objc_msgSend)(self, @selector(name)) : nil;

	alioth_fn_took("-bitcodeData", name, began, FC_BITCODES, FC_BITCODE_T);
	return data;
}

/* (S2.5: also for metal_fnconst_fold alone, `timed_too` NO -- then -bitcodeData is left as it is) */
static void
alioth_time_functions(BOOL timed_too)
{
	Class library = objc_lookUpClass("_MTLLibrary"), function = timed_too ? objc_lookUpClass("_MTLFunction") : Nil;
	Method m;
	unsigned timed = 0;

	if (library != Nil && (m = class_getInstanceMethod(library, sel_registerName("newFunctionWithName:"))) != NULL) {
		alioth_fn_plain_imp = (id (*)(id, SEL, NSString *))method_setImplementation(m, (IMP)alioth_fn_plain);
		timed++;
	}
	if (library != Nil &&
	    (m = class_getInstanceMethod(library, sel_registerName("newFunctionWithName:constantValues:error:"))) != NULL) {
		alioth_fn_values_imp = (id (*)(id, SEL, NSString *, id, NSError **))method_setImplementation(m,
		    (IMP)alioth_fn_values);
		timed++;
	}
	if (library != Nil &&
	    (m = class_getInstanceMethod(library, sel_registerName("newFunctionWithDescriptor:error:"))) != NULL) {
		alioth_fn_desc_imp = (id (*)(id, SEL, id, NSError **))method_setImplementation(m, (IMP)alioth_fn_desc);
		timed++;
	}
	if (function != Nil && (m = class_getInstanceMethod(function, sel_registerName("bitcodeData"))) != NULL) {
		alioth_bitcode_imp = (id (*)(id, SEL))method_setImplementation(m, (IMP)alioth_bitcode);
		timed++;
	}
	if (timed_too) {
		rw_print("metal_stats=1: Metal's own function making timed (%u of 4 methods found: _MTLLibrary %s, _MTLFunction "
		         "%s)\n", timed, library != Nil ? "yes" : "no", function != Nil ? "yes" : "no");
	} else {
		rw_print("metal_fnconst_fold: %u of _MTLLibrary's 3 function methods taken over (%s)\n", timed,
		         library != Nil ? "the class found" : "no _MTLLibrary: nothing folded");
	}
}

/* once, when the device is made: the boot-arg read, and -nextDrawable timed when it is on */
static void
alioth_stats_setup(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;
		Class layer;
		Method m;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
			return;
		}
		alioth_fold_setup(args);        /* (2026-12-14, S2.5) metal_fnconst_fold= */
		if (strstr(args, "metal_stats=1") == NULL) {
			if (alioth_fold_mode != 0) {
				alioth_time_functions(NO);      /* (the fold's own swaps, nothing timed) */
			}
			return;
		}
		mach_timebase_info(&alioth_timebase);
		layer = objc_getClass("CAMetalLayer");
		m = layer != Nil ? class_getInstanceMethod(layer, sel_registerName("nextDrawable")) : NULL;
		if (m != NULL) {
			alioth_next_drawable_imp = (id (*)(id, SEL))method_setImplementation(m, (IMP)alioth_next_drawable);
		}
		alioth_stats_on = true;
		rw_print("metal_stats=1: where command buffers' time goes, a line every 2 s (-nextDrawable %s)\n",
		         m != NULL ? "timed too" : "not found, not timed");
		alioth_time_functions(YES);     /* (2026-12-13, S2.4) */
	});
}

/*
 * (the K40's) MTLSharedEventListener on this port. +alloc hands out an MTLSharedEventListenerInternal, whose
 * -initWithDispatchQueue: and -init make an IOKit notification port, give it the queue, and then register the pair with
 * a call that fails here -- and answer nil (20F66: 0x181b19ec0, the branch at +140; -init at +136). An engine that waits
 * on a shared event through a listener then has nil, and this driver's events took a nil listener as an exception
 * (System Check's metal.event). Those events never use that port -- they put the block on the listener's queue
 * themselves (-[AliothMetalEvent notifyListener:atValue:block:]) -- so in a process this driver is loaded in, the two
 * initialisers are replaced by ones that do the same less the registration: the port made and given the queue, both
 * kept in the ivars Apple's own -dealloc lets go of.
 */
static Method
alioth_own_method(Class cls, SEL selector)
{
	unsigned count = 0;
	Method *methods = class_copyMethodList(cls, &count), found = NULL;

	for (unsigned i = 0; i < count && found == NULL; i++) {
		if (method_getName(methods[i]) == selector) {
			found = methods[i];
		}
	}
	free(methods);
	return found;
}

static id
alioth_listener_init_queue(id self, SEL selector, dispatch_queue_t queue)
{
	Class internal = objc_getClass("MTLSharedEventListenerInternal");
	Ivar queue_ivar = class_getInstanceVariable(internal, "_dispatchQueue");
	Ivar port_ivar = class_getInstanceVariable(internal, "_notificationPort");
	struct objc_super above = { self, class_getSuperclass(internal) };
	IONotificationPortRef port;

	(void)selector;
	self = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&above, sel_registerName("init"));
	if (self == nil) {
		return nil;
	}
	if (queue == NULL || (port = IONotificationPortCreate(MACH_PORT_NULL)) == NULL) {
		[self release];
		return nil;
	}
	*(IONotificationPortRef *)((char *)self + ivar_getOffset(port_ivar)) = port;
	*(dispatch_queue_t *)((char *)self + ivar_getOffset(queue_ivar)) = (dispatch_queue_t)[(id)queue retain];
	IONotificationPortSetDispatchQueue(port, queue);
	return self;
}

static id
alioth_listener_init(id self, SEL selector)
{
	dispatch_queue_t queue = dispatch_queue_create("MTLSharedEventListener", NULL);
	id made = alioth_listener_init_queue(self, selector, queue);

	[(id)queue release];
	return made;
}

static void
alioth_listener_fix(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		Class internal = objc_getClass("MTLSharedEventListenerInternal");
		Method with_queue = internal != Nil ? alioth_own_method(internal, sel_registerName("initWithDispatchQueue:")) :
		    NULL;
		Method plain = internal != Nil ? alioth_own_method(internal, sel_registerName("init")) : NULL;

		if (with_queue == NULL || plain == NULL || class_getInstanceVariable(internal, "_dispatchQueue") == NULL ||
		    class_getInstanceVariable(internal, "_notificationPort") == NULL) {
			rw_print("MTLSharedEventListenerInternal is not as 20F66 has it: its initialisers are left as they "
			         "are, and answer nil here\n");
			return;
		}
		method_setImplementation(with_queue, (IMP)alioth_listener_init_queue);
		method_setImplementation(plain, (IMP)alioth_listener_init);
	});
}

/* the library's lock; a wait for it, when another thread holds it, is counted (metal_stats=1) */
static void
alioth_gpu_lock(void)
{
	if (pthread_mutex_trylock(&alioth_gpu) != 0) {
		uint64_t t0 = alioth_stat_now();

		pthread_mutex_lock(&alioth_gpu);
		alioth_stat(ST_LOCK, t0);
	}
}

/*
 * (the K40's, 11-17) metal_stats=1: the window's longest hold of the lock and the call that held it. Round b44: with a
 * pipeline's stages made unlocked (5acb84a) a commit still waited 46-60 ms for the lock while Flutter made its
 * pipelines -- something else holds it that long. The depth is this thread's (the lock is recursive, and the library
 * lets go of one level while it translates: alioth_gpu_give / _take); the rest is written only by the holder.
 */
static __thread unsigned alioth_lock_depth;
static uint64_t alioth_lock_since;

static void
alioth_lock_held(const char *what)
{
	if (alioth_lock_depth++ == 0) {
		alioth_lock_name = what;
		alioth_lock_since = alioth_stats_on ? mach_absolute_time() : 0;
	}
}

static void
alioth_lock_letting_go(void)
{
	if (alioth_lock_depth != 0 && --alioth_lock_depth == 0 && alioth_lock_since != 0) {
		uint64_t held = mach_absolute_time() - alioth_lock_since;

		if (held > __atomic_load_n(&alioth_lock_hold_max, __ATOMIC_RELAXED)) {
			alioth_lock_hold_what = alioth_lock_name;
			__atomic_store_n(&alioth_lock_hold_max, held, __ATOMIC_RELAXED);
		}
		alioth_lock_since = 0;
	}
}

#define GPU_LOCKED(ret, name, params, args) \
	static ret (*unlocked_##name) params; \
	static ret locked_##name params \
	{ \
		alioth_gpu_lock(); \
		alioth_lock_held(#name); \
		ret gpu_locked_result = unlocked_##name args; \
		alioth_lock_letting_go(); \
		pthread_mutex_unlock(&alioth_gpu); \
		return gpu_locked_result; \
	}
#define GPU_LOCKED_VOID(name, params, args) \
	static void (*unlocked_##name) params; \
	static void locked_##name params \
	{ \
		alioth_gpu_lock(); \
		alioth_lock_held(#name); \
		unlocked_##name args; \
		alioth_lock_letting_go(); \
		pthread_mutex_unlock(&alioth_gpu); \
	}
#define GPU_LOCK_WRAP(name) \
	do { \
		if (mesa.name != NULL) { \
			unlocked_##name = mesa.name; \
			mesa.name = locked_##name; \
		} \
	} while (0)

GPU_LOCKED(struct rwa_device *, device_open, (char *w, size_t ws), (w, ws))
GPU_LOCKED_VOID(device_close, (struct rwa_device *d), (d))
GPU_LOCKED(struct rwa_buffer *, buffer_create, (struct rwa_device *d, size_t n, char *w, size_t ws), (d, n, w, ws))
GPU_LOCKED_VOID(buffer_destroy, (struct rwa_buffer *b), (b))
GPU_LOCKED(struct rwa_compute *, compute_create, (struct rwa_device *d, const void *bc, size_t n, const char *e,
    struct rwa_compute_info *i, char *w, size_t ws), (d, bc, n, e, i, w, ws))
GPU_LOCKED_VOID(compute_destroy, (struct rwa_compute *c), (c))
/*
 * (11-21, WEEK-1121 E3) texture_write -- -replaceRegion: -- held the lock 6-17 ms at Flutter's launches (metal_stats
 * "held longest", rounds b108/b112): the bytes copied into the texture with every other thread's GPU work waiting.
 * Boot-arg metal_upload=1: the library's three steps instead (texture_write_begin maps, under the lock; the copy with
 * the lock let go; texture_write_end unmaps, under the lock -- Mesa's texture_subdata is these three with the same
 * flags). Only at the lock's outermost level (a nested call keeps the old way: the lock is recursive and would not be
 * let go anyway), and only with a library that has the three. Without the boot-arg: the old way, all under the lock.
 */
static bool metal_upload_split;         /* boot-arg metal_upload=1, read where the library is loaded */
static int (*unlocked_texture_write)(struct rwa_texture *t, unsigned l, unsigned s, const unsigned o[3],
    const unsigned z[3], const void *b, size_t st, char *w, size_t ws);

static int
locked_texture_write(struct rwa_texture *t, unsigned l, unsigned s, const unsigned o[3], const unsigned z[3],
    const void *b, size_t st, char *w, size_t ws)
{
	int result;

	if (metal_upload_split && alioth_lock_depth == 0 && b != NULL && mesa.texture_write_begin != NULL &&
	    mesa.texture_write_copy != NULL && mesa.texture_write_end != NULL) {
		struct rwa_texture_upload upload;

		alioth_gpu_lock();
		alioth_lock_held("texture_write_begin");
		result = mesa.texture_write_begin(t, l, s, o, z, st, &upload, w, ws);
		alioth_lock_letting_go();
		pthread_mutex_unlock(&alioth_gpu);
		if (result != 0) {
			return result;
		}
		mesa.texture_write_copy(&upload, b);
		alioth_gpu_lock();
		alioth_lock_held("texture_write_end");
		mesa.texture_write_end(t, &upload);
		alioth_lock_letting_go();
		pthread_mutex_unlock(&alioth_gpu);
		return 0;
	}
	alioth_gpu_lock();
	alioth_lock_held("texture_write");
	result = unlocked_texture_write(t, l, s, o, z, b, st, w, ws);
	alioth_lock_letting_go();
	pthread_mutex_unlock(&alioth_gpu);
	return result;
}
GPU_LOCKED(int, texture_read, (struct rwa_texture *t, unsigned l, unsigned s, const unsigned o[3],
    const unsigned z[3], void *b, size_t st, char *w, size_t ws), (t, l, s, o, z, b, st, w, ws))
GPU_LOCKED(int, depth_read, (struct rwa_texture *t, unsigned l, unsigned s, const unsigned o[3], const unsigned z[3],
    float *dp, uint8_t *sp, char *w, size_t ws), (t, l, s, o, z, dp, sp, w, ws))
GPU_LOCKED_VOID(texture_destroy, (struct rwa_texture *t), (t))
GPU_LOCKED(struct rwa_sampler *, sampler_create, (struct rwa_device *d, const struct rwa_sampler_state *s, char *w,
    size_t ws), (d, s, w, ws))
GPU_LOCKED_VOID(sampler_destroy, (struct rwa_sampler *s), (s))
GPU_LOCKED(int, dispatch, (struct rwa_compute *c, const struct rwa_bindings *b, const unsigned g[3],
    const unsigned z[3], char *w, size_t ws), (c, b, g, z, w, ws))
GPU_LOCKED(int, dispatch_buffers, (struct rwa_compute *c, const struct rwa_bindings *b,
    const struct rwa_buffer_bind *t, unsigned n, const unsigned g[3], const unsigned z[3], char *w, size_t ws),
    (c, b, t, n, g, z, w, ws))
GPU_LOCKED(int, dispatch_base, (struct rwa_compute *c, const struct rwa_bindings *b, const struct rwa_buffer_bind *t,
    unsigned n, const unsigned g[3], const unsigned z[3], const unsigned o[3], char *w, size_t ws),
    (c, b, t, n, g, z, o, w, ws))
GPU_LOCKED(int, dispatch_grid, (struct rwa_compute *c, const struct rwa_bindings *b, const struct rwa_buffer_bind *t,
    unsigned n, const unsigned g[3], const unsigned z[3], const unsigned o[3], const unsigned gt[3],
    const unsigned fs[3], char *w, size_t ws), (c, b, t, n, g, z, o, gt, fs, w, ws))
GPU_LOCKED(int, argbuf_encode_buffer, (struct rwa_buffer *d, size_t o, unsigned i, struct rwa_buffer *b, size_t bo,
    char *w, size_t ws), (d, o, i, b, bo, w, ws))
GPU_LOCKED(int, argbuf_encode_texture, (struct rwa_buffer *d, size_t o, unsigned i, struct rwa_texture *t, char *w,
    size_t ws), (d, o, i, t, w, ws))
GPU_LOCKED(int, argbuf_encode_sampler, (struct rwa_buffer *d, size_t o, unsigned i, struct rwa_sampler *s, char *w,
    size_t ws), (d, o, i, s, w, ws))
GPU_LOCKED(struct rwa_render *, render_create, (struct rwa_device *d, const void *fb, size_t fn, const char *fe,
    const void *vb, size_t vn, const char *ve, const struct rwa_render_shape *s, struct rwa_render_info *i, char *w,
    size_t ws), (d, fb, fn, fe, vb, vn, ve, s, i, w, ws))
/* (2026-12-14, S2.5) the same two with a fold's constants (metal_fnconst_fold=1), under the lock as they are */
GPU_LOCKED(struct rwa_render *, render_create_fc, (struct rwa_device *d, const void *vb, size_t vn, const char *ve,
    const void *fb, size_t fn, const char *fe, const struct rwa_render_shape *s, struct rwa_stage_constants *vc,
    struct rwa_stage_constants *fc, struct rwa_render_info *i, char *w, size_t ws), (d, vb, vn, ve, fb, fn, fe, s, vc, fc,
    i, w, ws))
GPU_LOCKED(struct rwa_compute *, compute_create_fc, (struct rwa_device *d, const void *bc, size_t n, const char *e,
    struct rwa_stage_constants *c, struct rwa_compute_info *i, char *w, size_t ws), (d, bc, n, e, c, i, w, ws))
GPU_LOCKED_VOID(render_destroy, (struct rwa_render *r), (r))
GPU_LOCKED(int, render_draw, (struct rwa_render *r, const struct rwa_draw *dr, char *w, size_t ws), (r, dr, w, ws))
GPU_LOCKED(int, render_clear, (struct rwa_device *d, struct rwa_texture *const *c, unsigned n, const float *cc,
    struct rwa_texture *z, const float *cz, const unsigned *cs, char *w, size_t ws), (d, c, n, cc, z, cz, cs, w, ws))
GPU_LOCKED(struct rwa_texture *, split_zs_begin, (struct rwa_texture *z, struct rwa_texture *s, unsigned load,
    char *w, size_t ws), (z, s, load, w, ws))
GPU_LOCKED(int, split_zs_finish, (struct rwa_texture *t, struct rwa_texture *z, struct rwa_texture *s, unsigned store,
    struct rwa_texture *rz, struct rwa_texture *rs, char *w, size_t ws), (t, z, s, store, rz, rs, w, ws))
GPU_LOCKED(struct rwa_depth_stencil *, depth_stencil_create, (struct rwa_device *d,
    const struct rwa_depth_stencil_state *s, char *w, size_t ws), (d, s, w, ws))
GPU_LOCKED_VOID(depth_stencil_destroy, (struct rwa_depth_stencil *s), (s))
GPU_LOCKED(int, finish, (struct rwa_device *d, char *w, size_t ws), (d, w, ws))
GPU_LOCKED(int, compute_threadgroup_bytes, (struct rwa_compute *c, unsigned n, char *w, size_t ws), (c, n, w, ws))
GPU_LOCKED(int, compute_threadgroup_bytes_at, (struct rwa_compute *c, unsigned i, unsigned n, char *w, size_t ws),
    (c, i, n, w, ws))
GPU_LOCKED(int, texture_resolve, (struct rwa_device *d, struct rwa_texture *s, struct rwa_texture *t, char *w,
    size_t ws), (d, s, t, w, ws))
GPU_LOCKED(struct rwa_texture *, texture_view, (struct rwa_texture *t, const struct rwa_texture_shape *s, char *w,
    size_t ws), (t, s, w, ws))
GPU_LOCKED(struct rwa_texture *, texture_subview, (struct rwa_texture *t, const struct rwa_texture_shape *s,
    unsigned bl, unsigned nl, unsigned bs, unsigned ns, char *w, size_t ws), (t, s, bl, nl, bs, ns, w, ws))
GPU_LOCKED(int, texture_mipmaps, (struct rwa_texture *t, char *w, size_t ws), (t, w, ws))
GPU_LOCKED(void *, flush, (struct rwa_device *d, unsigned f), (d, f))
GPU_LOCKED(int, buffer_copy, (struct rwa_buffer *d, size_t do_, struct rwa_buffer *s, size_t so, size_t n, char *w,
    size_t ws), (d, do_, s, so, n, w, ws))
GPU_LOCKED(int, buffer_fill, (struct rwa_buffer *b, size_t o, size_t n, unsigned char v, char *w, size_t ws),
    (b, o, n, v, w, ws))
GPU_LOCKED(int, texture_copy, (struct rwa_texture *d, unsigned dl, unsigned ds, const unsigned dor[3],
    struct rwa_texture *s, unsigned sl, unsigned ss, const unsigned sor[3], const unsigned z[3], char *w, size_t ws),
    (d, dl, ds, dor, s, sl, ss, sor, z, w, ws))
GPU_LOCKED(int, buffer_wait, (struct rwa_buffer *b, unsigned fw, char *w, size_t ws), (b, fw, w, ws))
GPU_LOCKED(int, texture_swizzle, (struct rwa_texture *t, const unsigned char *s, char *w, size_t ws), (t, s, w, ws))
GPU_LOCKED(int, texture_discard, (struct rwa_device *d, struct rwa_texture *t, char *w, size_t ws), (d, t, w, ws))
GPU_LOCKED(int, texture_zero, (struct rwa_texture *t, char *w, size_t ws), (t, w, ws))
GPU_LOCKED(int, texture_aspect_read, (struct rwa_texture *t, unsigned l, unsigned s, const unsigned *o,
    const unsigned *z, unsigned a, void *b, size_t st, size_t im, char *w, size_t ws),
    (t, l, s, o, z, a, b, st, im, w, ws))
GPU_LOCKED(int, texture_aspect_write, (struct rwa_texture *t, unsigned l, unsigned s, const unsigned *o,
    const unsigned *z, unsigned a, const void *b, size_t st, size_t im, char *w, size_t ws),
    (t, l, s, o, z, a, b, st, im, w, ws))
GPU_LOCKED(int, texture_ubwc_clear, (struct rwa_texture *t, char *w, size_t ws), (t, w, ws))
GPU_LOCKED(struct rwa_query *, query_begin, (struct rwa_device *d, unsigned b, char *w, size_t ws), (d, b, w, ws))
GPU_LOCKED(int, query_end, (struct rwa_query *q, char *w, size_t ws), (q, w, ws))
GPU_LOCKED(int, query_result, (struct rwa_query *q, unsigned wait, uint64_t *r, char *w, size_t ws), (q, wait, r, w, ws))
GPU_LOCKED_VOID(query_destroy, (struct rwa_query *q), (q))
/* (12-09, metal_nocopy=1) a pipeline's reflection too: it allocates on the pipeline's own context, and a command buffer's
 * run asks it then (-aliothWrittenSlots:textures:) while an application may ask it on another thread */
static BOOL alioth_nocopy_on(void);
GPU_LOCKED(int, render_arguments, (struct rwa_render *r, unsigned s, struct rwa_argument *o, unsigned m, unsigned *c,
    char *w, size_t ws), (r, s, o, m, c, w, ws))
GPU_LOCKED(int, compute_arguments, (struct rwa_compute *cp, struct rwa_argument *o, unsigned m, unsigned *c, char *w,
    size_t ws), (cp, o, m, c, w, ws))

/*
 * (the K40's) rwa_finish in its two halves: flushed with a fence under the library's lock, the fence waited for
 * outside it (rwa_fence_wait takes no lock), so that no other thread's calls stand behind the GPU's work. Whole,
 * the finish held the lock for all of the wait: metal_stats=1 had it "held elsewhere" 26 times in 2 s, 5.7 ms each,
 * while VectorKit drew (logs/094301).
 */
static int
alioth_flush_wait(struct rwa_device *device, char *why, size_t size)
{
	if (mesa.flush != NULL && mesa.fence_wait != NULL) {
		return mesa.fence_wait(device, mesa.flush(device, 1), why, size);
	}
	return mesa.finish(device, why, size);
}

/* a wait for the GPU inside -commit (a blit, an indirect draw), counted with metal_stats=1 */
static int
alioth_finish(struct rwa_device *device, char *why, size_t size)
{
	uint64_t t0 = alioth_stat_now();
	int rc = alioth_flush_wait(device, why, size);

	alioth_stat(ST_FINISH, t0);
	return rc;
}

static NSUInteger alioth_texel_bytes(NSUInteger format);     /* (with the blit encoder, below) */
/* (2026-12-07, R-9 G3) MTLPixelFormatYCBCR8_420_2P, in Metal's private block 500-629, and whether this process serves it
 * (as an RGBA8 copy: -[AliothMetalDevice aliothYCbCrTextureFor:surface:plane:] says how) */
#define ALIOTH_YCBCR8_420_2P    500u
static BOOL alioth_ycbcr_on(void);

/* (the K40's, 11-16) one of freedreno's trace lines (metal_fd_trace=1, tools/mesa/metal/fd6-msrtt-trace.patch) */
static void
alioth_fd_trace_line(const char *line)
{
	rw_print("fd: %s\n", line);
}

/* Loaded once, and its absence is an answer rather than a crash: without the GPU there is
 * no library worth loading, and the device object still has to exist. */
static bool
mesa_available(void)
{
	static bool tried;

	if (tried) {
		return mesa.handle != NULL;
	}
	tried = true;
	BOOL fd_trace = NO;     /* (11-16) boot-arg metal_fd_trace=1: freedreno's trace lines here (rwa_set_trace) */
	/*
	 * (the K40's, 11-16) boot-arg metal_fd_debug=FLAGS (a test road): freedreno's own FD_MESA_DEBUG for this
	 * library, comma-separated as freedreno takes them (nobin, nogmem, ...), set before its screen reads it once.
	 * Flutter's drawable came out all zero after the GPU when its 300-draw pass was resolved in the tiles (round b16,
	 * metal_drawable_peek) while a one-draw pass of the same shape was right; nobin says whether hardware binning --
	 * tiles its pass found empty are skipped -- is what loses it.
	 */
	{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;
		const char *at;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0) {
			fd_trace = strstr(args, "metal_fd_trace=1") != NULL;
		}
		/* (11-17) metal_msaa_clear=0: a multisample pass's clear by u_blitter's draw again, not as the tiles' own
		 * clear (tools/mesa/metal/fd6-msrtt-clear.patch, HAKIOS_FD_MSAA_CLEAR) */
		if (strstr(args, "metal_msaa_clear=0") != NULL && getenv("HAKIOS_FD_MSAA_CLEAR") == NULL) {
			setenv("HAKIOS_FD_MSAA_CLEAR", "0", 0);
			rw_print("metal_msaa_clear=0: a multisample pass is cleared by a draw (u_blitter), as before 11-17\n");
		}
		/* (11-17) metal_gpu_trace=1: freedreno's GPU timestamps around every render pass, its binning, and which road
		 * (GMEM: its bins / system memory) -- Mesa's u_trace "print", only those few tracepoints (none per bin) -- into
		 * gputrace-PROGRAM-PID.txt in this process's temporary directory: where a frame's GPU time goes, pass by pass.
		 * A test road: every timestamp is a wait of the GPU's own. */
		if (strstr(args, "metal_gpu_trace=1") != NULL && getenv("MESA_GPU_TRACES") == NULL) {
			char dir[900] = "", file[1024];
			size_t n = confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof(dir));

			if (n == 0 || n > sizeof(dir)) {
				strlcpy(dir, "/tmp/", sizeof(dir));
			}
			snprintf(file, sizeof(file), "%sgputrace-%s-%d.txt", dir, getprogname(), (int)getpid());
			setenv("MESA_GPU_TRACES", "print", 0);
			setenv("MESA_GPU_TRACEFILE", file, 0);
			setenv("FD_GPU_TRACEPOINT", "-all,render_pass,binning_ib,render_gmem,render_sysmem,flush_batch", 0);
			rw_print("metal_gpu_trace=1: the GPU's time of every render pass into %s\n", file);
		}
		/* (11-18) metal_dump_air=1: every stage module a pipeline is made from written once into this process's
		 * temporary directory as air-ENTRY-HASH.bc (air_metal.c dump_air, HAKIOS_AIR_DUMP) -- the shaders an app
		 * compiles at run time, for the PC's air2nir / ir3_compiler. A test road. */
		if (strstr(args, "metal_dump_air=1") != NULL && getenv("HAKIOS_AIR_DUMP") == NULL) {
			char dir[900] = "";
			size_t n = confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof(dir));

			if (n == 0 || n > sizeof(dir)) {
				strlcpy(dir, "/tmp/", sizeof(dir));
			}
			setenv("HAKIOS_AIR_DUMP", dir, 0);
			rw_print("metal_dump_air=1: every pipeline's stage modules into %sair-*.bc\n", dir);
		}
		/* (11-27) metal_ptr_slots=1: a pointer kept in a local -- Photos' grid renderer, VFX, QuartzCore's
		 * fixed_frag_lph_* -- translated instead of refused (air_to_nir.c store_pointer_slot, HAKIOS_AIR_PTR_SLOTS);
		 * (12-02) on unless =0: the daily line's, now the default */
		if (strstr(args, "metal_ptr_slots=0") == NULL && getenv("HAKIOS_AIR_PTR_SLOTS") == NULL) {
			setenv("HAKIOS_AIR_PTR_SLOTS", "1", 0);
			rw_print("metal_ptr_slots=1: pointers kept in locals translated\n");
		}
		/* (11-27) metal_out_once=1: a shader that stores an output on two paths (a return inside a branch) gets
		 * its outputs as temporaries copied out once at the end (air_finalize.c outputs_stored_twice,
		 * HAKIOS_AIR_OUT_ONCE) -- ir3 otherwise keeps the last store it compiles; (12-02) on unless =0, as above */
		if (strstr(args, "metal_out_once=0") == NULL && getenv("HAKIOS_AIR_OUT_ONCE") == NULL) {
			setenv("HAKIOS_AIR_OUT_ONCE", "1", 0);
			rw_print("metal_out_once=1: outputs stored on two paths copied out once\n");
		}
		/* (2026-12-10, W11) metal_vs_out32=1: a vertex stage's 16-bit outputs stored as 32 bits -- the a6xx
		 * links a vertex output from a full register only, and ir3 left Impeller's porter-duff v_color (every
		 * ColorFilter.mode over a layer) in a half one (air_finalize.c widen_vs_outputs16, HAKIOS_AIR_VS_OUT32).
		 * metal_quad_helpers=1: helper invocations for a fragment stage that samples with an implicit LOD or takes
		 * dfdx/dfdy (PIXLODENABLE; air_finalize.c fs_takes_derivatives, HAKIOS_AIR_QUAD_HELPERS). DEFAULTS since
		 * 2026-12-10 (the owner; the phone: LocalSend's logo right, G-PHONE unchanged): =0 turns each off */
		if (!bootarg_off(args, "metal_vs_out32") && getenv("HAKIOS_AIR_VS_OUT32") == NULL) {
			setenv("HAKIOS_AIR_VS_OUT32", "1", 0);
			rw_print("metal_vs_out32=1: vertex stages' 16-bit outputs stored as 32 bits\n");
		}
		if (!bootarg_off(args, "metal_quad_helpers") && getenv("HAKIOS_AIR_QUAD_HELPERS") == NULL) {
			setenv("HAKIOS_AIR_QUAD_HELPERS", "1", 0);
			rw_print("metal_quad_helpers=1: helper invocations for fragment stages that take derivatives\n");
		}
		/* (2026-12-21) metal_split_locals=1: an alloca that is only loaded and stored as 32-bit words through its own
		 * getelementptrs is a local array of its own and not bytes of the one scratch block (air_to_nir.c
		 * split_locals, HAKIOS_AIR_SPLIT_LOCALS) -- ir3 then keeps it in registers (up to 256 bytes) or as constant
		 * data, where the scratch block was private memory (ldp/stp) for every pixel: Yamanote Rush's cab LCD, 19
		 * HLSLcc temporaries, 249 stp and 284 ldp a pixel, ~75 ms of its 4x MSAA scene pass. Part of the translation
		 * cache's key. (2026-12-21, run I: the pass 107.8 -> 43.2 ms with the cab drawn, ~8 -> ~16 fps) on by default
		 * since the owner's word, metal_split_locals=0 turns it off */
		if (!bootarg_off(args, "metal_split_locals") && getenv("HAKIOS_AIR_SPLIT_LOCALS") == NULL) {
			setenv("HAKIOS_AIR_SPLIT_LOCALS", "1", 0);
			rw_print("metal_split_locals=1: locals used as 32-bit words are arrays of their own, not scratch\n");
		}
		/* (2026-12-22) metal_fp_contract=1: a float add / subtract / multiply / divide Metal compiled in its fast mode
		 * (nnan ninf nsz, no contract) is not `exact` in NIR, so a multiply is fused into the add after it and
		 * constants are gathered (air_to_nir.c fp_contract_licensed, HAKIOS_AIR_FP_CONTRACT) -- a different last bit,
		 * so off by default; Yamanote Rush's YR/Toon -3.3 % instructions, its 67 modules -3.4 %. Part of the
		 * translation cache's key */
		if ((at = strstr(args, "metal_fp_contract=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_AIR_FP_CONTRACT") == NULL) {
			setenv("HAKIOS_AIR_FP_CONTRACT", "1", 0);
			rw_print("metal_fp_contract=1: fast-math float operators may be fused and reassociated\n");
		}
		if (bootarg_off(args, "metal_atomic_sub")) {
			setenv("HAKIOS_AIR_ATOMIC_SUB", "0", 0);
		}
		if (bootarg_off(args, "metal_pack_srgb")) {
			setenv("HAKIOS_AIR_PACK_SRGB", "0", 0);
		}
		/* SC85: leave the old translation available for isolated comparisons. */
		if (bootarg_off(args, "metal_scalar_clip"))
			setenv("HAKIOS_AIR_SCALAR_CLIP", "0", 0);
		if (bootarg_off(args, "metal_integer_bits"))
			setenv("HAKIOS_AIR_INTEGER_BITS", "0", 0);
		/* (11-18) metal_air_disk=0: no translation cache on disk (air_metal.c translate_disk, HAKIOS_AIR_DISK) --
		 * every launch translates its pipelines' AIR again, as before */
		if (strstr(args, "metal_air_disk=0") != NULL && getenv("HAKIOS_AIR_DISK") == NULL) {
			setenv("HAKIOS_AIR_DISK", "0", 0);
			rw_print("metal_air_disk=0: no translation cache on disk\n");
		}
		/* (11-17) metal_air_cache=0: every render pipeline stage translated again, not once a process
		 * (air_metal.c translate_cached, HAKIOS_AIR_CACHE) */
		if (strstr(args, "metal_air_cache=0") != NULL && getenv("HAKIOS_AIR_CACHE") == NULL) {
			setenv("HAKIOS_AIR_CACHE", "0", 0);
			rw_print("metal_air_cache=0: every render pipeline's stages translated from their AIR again\n");
		}
		/* (2026-12-22, issue #11) metal_packed16_high=1: Metal's four packed 16-bit formats (B5G6R5Unorm 40,
		 * A1BGR5Unorm 41, ABGR4Unorm 42, BGR5A1Unorm 43) served with their colour channels named from the HIGH end
		 * again, as until 12-22 (air_metal.c packed16_served, HAKIOS_METAL_PACKED16_HIGH): the comparison road for
		 * a home screen drawn with ca_metal=1 whose 43 textures come out with red and blue exchanged. By default
		 * they are Apple's layout (MoltenVK's and an Apple M4's): Maps' satellite tiles (40) need it */
		if ((at = strstr(args, "metal_packed16_high=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_METAL_PACKED16_HIGH") == NULL) {
			setenv("HAKIOS_METAL_PACKED16_HIGH", "1", 0);
			rw_print("metal_packed16_high=1: the packed 16-bit formats (40-43) with red and blue in each other's "
			    "place, as before 12-22\n");
		}
		/* (2026-12-22, issue #11) two stencil switches of the library's (air_metal.c rwa_device):
		 *   metal_stencil_clamp=0    a stencil reference above 255 masked to its low byte again, as until
		 *                            12-22 (HAKIOS_METAL_STENCIL_CLAMP); by default it is clamped to 255,
		 *                            Apple's measured behaviour (System Check metal.stencil.ref)
		 *   metal_stencil_twoface=0  the back face's stencil state enabled only when the faces' descriptors
		 *                            differ, as until 12-23 (HAKIOS_METAL_STENCIL_TWOFACE=0). By default
		 *                            (2026-12-23: System Check 47 metal.stencil.ref and
		 *                            metal.apple.stencil.refs passed with it on the phone) it is enabled
		 *                            whenever the stencil is, so that back-facing triangles test against
		 *                            the draw's back reference */
		if (bootarg_off(args, "metal_stencil_clamp") && getenv("HAKIOS_METAL_STENCIL_CLAMP") == NULL) {
			setenv("HAKIOS_METAL_STENCIL_CLAMP", "0", 0);
			rw_print("metal_stencil_clamp=0: stencil references above 255 masked to their low byte, as "
			    "before 12-22\n");
		}
		if (bootarg_off(args, "metal_stencil_twoface") && getenv("HAKIOS_METAL_STENCIL_TWOFACE") == NULL) {
			setenv("HAKIOS_METAL_STENCIL_TWOFACE", "0", 0);
			rw_print("metal_stencil_twoface=0: the back stencil face enabled only when the faces differ, "
			    "back faces may test the front reference (as before 12-23)\n");
		}
		/* (11-17) metal_gmem_search=0: freedreno's own choice of bins, not the fewest that fit
		 * (tools/mesa/metal/fd-gmem-bins.patch, HAKIOS_FD_GMEM_SEARCH) */
		if (strstr(args, "metal_gmem_search=0") != NULL && getenv("HAKIOS_FD_GMEM_SEARCH") == NULL) {
			setenv("HAKIOS_FD_GMEM_SEARCH", "0", 0);
			rw_print("metal_gmem_search=0: freedreno's own choice of bins, as before 11-17\n");
		}
		/* (2026-12-23, the default) bins end where the CCU's colour cache begins in GMEM
		 * (tools/mesa/metal/fd6-gmem-ccu.patch says why: Yamanote Rush's strips). metal_gmem_ccu=0
		 * (HAKIOS_FD_GMEM_CCU=0): bins up to the whole GMEM, under the cache, as before */
		if (bootarg_off(args, "metal_gmem_ccu") && getenv("HAKIOS_FD_GMEM_CCU") == NULL) {
			setenv("HAKIOS_FD_GMEM_CCU", "0", 0);
			rw_print("metal_gmem_ccu=0: bins up to the whole GMEM, under the CCU's colour cache (as before 12-23)\n");
		}
		/* (2026-12-24, the default) a framebuffer fetch in the tiles reads a colour buffer multisampled in the tiles
		 * over a one-sample texture (a memoryless MSAA attachment resolved at the store) with the samples the bins
		 * hold (tools/mesa/metal/fd6-fbread-msrtt.patch says why: Apple Maps' satellite view, issue #11).
		 * metal_fbread_samples=0 (HAKIOS_FD_FBREAD_SAMPLES=0): the texture's one sample, as before */
		if (bootarg_off(args, "metal_fbread_samples") && getenv("HAKIOS_FD_FBREAD_SAMPLES") == NULL) {
			setenv("HAKIOS_FD_FBREAD_SAMPLES", "0", 0);
			rw_print("metal_fbread_samples=0: a framebuffer fetch in the tiles reads an MSRTT colour buffer as one "
			    "sample (as before 12-24)\n");
		}
		/* (2026-12-23, off until measured) metal_pred_max=N: a divergent leaf if whose arm has more than N NIR
		 * instructions branched over instead of predicated (tools/mesa/metal/ir3-wide-if-branch.patch says why:
		 * YR/Toon ran 2,344 predicated slots for every pixel); HAKIOS_IR3_PRED_MAX, Metal processes only */
		if ((at = strstr(args, "metal_pred_max=")) != NULL && getenv("HAKIOS_IR3_PRED_MAX") == NULL) {
			char v[12];
			size_t n = strspn(at + strlen("metal_pred_max="), "0123456789");

			if (n > 0 && n < sizeof(v)) {
				memcpy(v, at + strlen("metal_pred_max="), n);
				v[n] = '\0';
				setenv("HAKIOS_IR3_PRED_MAX", v, 0);
				rw_print("metal_pred_max=%s: if arms of more than %s instructions branched over, not predicated\n",
				    v, v);
			}
		}
		/* (2026-12-23, a diagnostic, off) metal_loop_cap=N: every loop of a shader left after N turns in all
		 * (1 = 1024) -- air_finalize.c says why (Yamanote Rush's hang); HAKIOS_AIR_LOOP_CAP */
		if ((at = strstr(args, "metal_loop_cap=")) != NULL && getenv("HAKIOS_AIR_LOOP_CAP") == NULL) {
			char v[12];
			size_t n = strspn(at + strlen("metal_loop_cap="), "0123456789");

			if (n > 0 && n < sizeof(v)) {
				memcpy(v, at + strlen("metal_loop_cap="), n);
				v[n] = '\0';
				setenv("HAKIOS_AIR_LOOP_CAP", v, 0);
				rw_print("metal_loop_cap=%s: every shader loop left after %s turns in all (a diagnostic)\n", v,
				    strcmp(v, "1") == 0 ? "1024" : v);
			}
		}
		/* (2026-12-23, off until measured) metal_half_f32=1|2: a shader's half arithmetic done in 32 bits, the
		 * converts between the two gone where values chain (air_finalize.c half_f32 says why: YR/Toon's 597 converts);
		 * 1 from where a float was narrowed to half, 2 also from half texture reads and fragment inputs;
		 * HAKIOS_AIR_HALF_F32 */
		if ((at = strstr(args, "metal_half_f32=")) != NULL && (at == args || at[-1] == ' ') &&
		    (at[15] == '1' || at[15] == '2') && getenv("HAKIOS_AIR_HALF_F32") == NULL) {
			char v[2] = { at[15], '\0' };

			setenv("HAKIOS_AIR_HALF_F32", v, 0);
			rw_print("metal_half_f32=%s: half arithmetic done in 32 bits%s\n", v,
			    v[0] == '2' ? ", from half texture reads and fragment inputs too" : "");
		}
		/* (2027-01-02, a test road, off) metal_flat_fs=N: a fragment stage of more than N NIR instructions gives one
		 * colour and calculates nothing: what it costs is the difference (air_finalize.c flat_fs; HAKIOS_AIR_FLAT_FS) */
		if ((at = strstr(args, "metal_flat_fs=")) != NULL && (at == args || at[-1] == ' ') &&
		    at[14] >= '1' && at[14] <= '9' && getenv("HAKIOS_AIR_FLAT_FS") == NULL) {
			char v[8];

			snprintf(v, sizeof(v), "%d", atoi(at + 14));
			setenv("HAKIOS_AIR_FLAT_FS", v, 0);
			rw_print("metal_flat_fs=%s: fragment stages of more instructions give one colour (A TEST ROAD: wrong pictures)\n", v);
		}
		/* (2026-12-23, a diagnostic, off) metal_draw_mark=1: after every draw the GPU writes a mark of it to one word of
		 * freedreno's control buffer as it leaves the render backend, so that a hung GPU tells which draw it is stuck
		 * at (tools/mesa/metal/fd6-draw-mark.patch says why: Yamanote Rush's hang); hkdrm_rd keeps the word and its
		 * late copy reads it again while the GPU is stuck; HAKIOS_FD_DRAW_MARK */
		if ((at = strstr(args, "metal_draw_mark=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_FD_DRAW_MARK") == NULL) {
			setenv("HAKIOS_FD_DRAW_MARK", "1", 0);
			rw_print("metal_draw_mark=1: every draw marked as it finishes (a diagnostic)\n");
		}
		/* (11-17) metal_ir3_threads=N: N shader compile threads (ir3q; freedreno's own is half the processors
		 * online, 3) -- tools/mesa/ir3-compile-threads.patch, HAKIOS_IR3_THREADS; a launch's first frames
		 * wait for that queue. THE DEFAULT is one fewer than the processors online (6 of 7): rounds b70/b71, every
		 * Flutter launch cold (mesa_cache=0), 3 -> 6 threads: its 10th frame 136 / 267 / 235 -> 107 / 169 / 210 ms
		 * after its first, the slowest frame 96 / 73 / 70 -> 77 / 61 / 48 ms, 120/s after either way.
		 * metal_ir3_threads=3 is freedreno's own again. */
		if (getenv("HAKIOS_IR3_THREADS") == NULL) {
			long online = sysconf(_SC_NPROCESSORS_ONLN);
			int threads = online > 1 ? (int)online - 1 : 1;

			if ((at = strstr(args, "metal_ir3_threads=")) != NULL) {
				int asked = atoi(at + strlen("metal_ir3_threads="));

				if (asked > 0 && asked <= 16) {
					threads = asked;
					rw_print("metal_ir3_threads=%d: %d shader compile threads\n", asked, asked);
				}
			}
			if (threads > 16) {
				threads = 16;
			}
			char value[8];

			snprintf(value, sizeof(value), "%d", threads);
			setenv("HAKIOS_IR3_THREADS", value, 0);
		}
		/* (11-16) metal_fd_vsc=DRAW,PRIM: freedreno's visibility streams' starting sizes a pipe (fd6_context.cc,
		 * HAKIOS_FD_VSC; tools/mesa/metal/fd6-msrtt-trace.patch) -- a test road */
		if ((at = strstr(args, "metal_fd_vsc=")) != NULL) {
			char sizes[48];
			size_t n = 0;

			at += strlen("metal_fd_vsc=");
			while (n + 1 < sizeof(sizes) && at[n] != '\0' && at[n] != ' ') {
				sizes[n] = at[n];
				n++;
			}
			sizes[n] = '\0';
			if (n != 0 && getenv("HAKIOS_FD_VSC") == NULL) {
				setenv("HAKIOS_FD_VSC", sizes, 0);
				rw_print("metal_fd_vsc=%s: freedreno's visibility streams start at these sizes a pipe (a test road)\n",
				    sizes);
			}
		}
		/* (2026-12-09, W10 P2b) metal_ubo_align=16 (or 32): a constant buffer at an offset of that multiple is bound
		 * where it is instead of copied (air_metal.c device_switches says why freedreno's 64 is not its own code's
		 * need; a diagnostic until System Check's pix.draw.ubo_offsets passes with it); metal_ubo_range=1: a copy no
		 * further than the shader reads -- HAKIOS_METAL_UBO_ALIGN, HAKIOS_METAL_UBO_RANGE */
		/* (12-10) both are DEFAULTS now (pix.draw.ubo_offsets exact on the A650, Runner's constant copies 123687 -> 0):
		 * metal_ubo_align=0 / metal_ubo_range=0 turn them off */
		if (!bootarg_off(args, "metal_ubo_align") && getenv("HAKIOS_METAL_UBO_ALIGN") == NULL) {
			int align = (at = strstr(args, "metal_ubo_align=")) != NULL && (at == args || at[-1] == ' ') ?
			    atoi(at + strlen("metal_ubo_align=")) : 16;

			if (align == 16 || align == 32) {
				char value[8];

				snprintf(value, sizeof(value), "%d", align);
				setenv("HAKIOS_METAL_UBO_ALIGN", value, 0);
				rw_print("metal_ubo_align=%d: constant buffers at offsets of %d bytes bound where they are, not "
				    "copied (the default; metal_ubo_align=0 turns it off)\n", align, align);
			}
		}
		if (!bootarg_off(args, "metal_ubo_range") && getenv("HAKIOS_METAL_UBO_RANGE") == NULL) {
			setenv("HAKIOS_METAL_UBO_RANGE", "1", 0);
			rw_print("metal_ubo_range=1: a constant buffer's copy no further than its shader reads\n");
		}
		/* (2026-12-09, W10 P2c) metal_bind_filter=1: a draw's constant, shader and vertex buffers that the context
		 * holds already, the same buffers at the same offsets, not bound again (air_metal.c rwa_device.bind_filter,
		 * HAKIOS_METAL_BIND_FILTER) */
		if ((at = strstr(args, "metal_bind_filter=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_METAL_BIND_FILTER") == NULL) {
			setenv("HAKIOS_METAL_BIND_FILTER", "1", 0);
			rw_print("metal_bind_filter=1: buffers a draw binds as the context holds them already are not bound "
			    "again\n");
		}
		/* (2026-12-10, W11 A2) THE PER-DRAW REPLAY, three switches, off by default:
		 *   metal_state_stream=1  freedreno streams a draw's state groups out of the submit's own BOs -- no BO
		 *                         reference and release per group, no table lookup for a BO it just appended, tables made
		 *                         their size at once (tools/mesa/fd-state-stream.patch, HAKIOS_FD_STATE_STREAM; the GL
		 *                         compositor's is gl_state_stream=1)
		 *   metal_keep_desc=1     a shader buffer or image slot bound again as it is keeps its descriptor, so its
		 *                         descriptor set is not made again (tools/mesa/metal/fd6-keep-desc.patch,
		 *                         HAKIOS_FD_KEEP_DESC)
		 *   metal_draw_lean=1     a draw does again only what can differ from the draw before (air_metal.c
		 *                         rwa_device.draw_lean, HAKIOS_METAL_DRAW_LEAN), and -runDraw: reads the library's
		 *                         pointers out of our objects instead of sending a message for each (alioth_draw_lean)
		 * Read at freedreno's first submit and at device_open, both after this. */
		if ((at = strstr(args, "metal_state_stream=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_FD_STATE_STREAM") == NULL) {
			setenv("HAKIOS_FD_STATE_STREAM", "1", 0);
			rw_print("metal_state_stream=1: freedreno streams each draw's state out of the submit's own buffers\n");
		}
		if ((at = strstr(args, "metal_keep_desc=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_FD_KEEP_DESC") == NULL) {
			setenv("HAKIOS_FD_KEEP_DESC", "1", 0);
			rw_print("metal_keep_desc=1: a shader buffer or image bound again as it is keeps its descriptor\n");
		}
		/* (2026-12-12, S2.0 e) metal_fbfetch_sysmem=N (1-4096): this library's freedreno renders in system memory a batch
		 * that goes on drawing on a colour buffer split earlier (another batch read or wrote what it drew) instead of
		 * restoring that buffer into GMEM -- the GL compositor's gl_reopen_sysmem -- and a batch that reads the
		 * framebuffer (CoreAnimation's blend modes) too, as gl_fbfetch_sysmem, when it has N draws or fewer. Under the
		 * Metal tree's own names (tools/mesa/metal/fd-sysmem-metal.patch: HAKIOS_FDM_REOPEN_SYSMEM,
		 * HAKIOS_FDM_FBFETCH_SYSMEM), which OpenGL ES's switches do not reach. Read at freedreno's first batch, after
		 * this. Off by default */
		if ((at = strstr(args, "metal_fbfetch_sysmem=")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_FDM_FBFETCH_SYSMEM") == NULL) {
			int n = atoi(at + strlen("metal_fbfetch_sysmem="));

			if (n >= 1 && n <= 4096) {
				char value[8];

				snprintf(value, sizeof(value), "%d", n);
				setenv("HAKIOS_FDM_REOPEN_SYSMEM", "1", 0);
				setenv("HAKIOS_FDM_FBFETCH_SYSMEM", value, 0);
				rw_print("metal_fbfetch_sysmem=%d: freedreno renders a split colour buffer's next batch in system "
				    "memory, one that reads the framebuffer too when it has %d draws or fewer\n", n, n);
			} else {
				rw_print("metal_fbfetch_sysmem=%d: not 1-4096; off\n", n);
			}
		}
		/* (2026-12-23) metal_zonly_sysmem=1: freedreno renders a pass that draws into a depth (or depth/stencil)
		 * attachment only -- no colour, one sample -- of 1 Mpx or more in system memory, not in tiles: a shadow map
		 * (Yamanote's 4096x2048 z32 pass, 7.35 ms a frame in 33 tiles, 2.3 ms in system memory; metal_gpu_trace=1).
		 * tools/mesa/metal/fd-zonly-sysmem.patch, HAKIOS_FDM_ZONLY_SYSMEM; metal_fd_trace=1 says which. Read at
		 * freedreno's first such batch, after this. Off by default */
		if ((at = strstr(args, "metal_zonly_sysmem=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_FDM_ZONLY_SYSMEM") == NULL) {
			setenv("HAKIOS_FDM_ZONLY_SYSMEM", "1", 0);
			rw_print("metal_zonly_sysmem=1: freedreno renders a depth-only pass of 1 Mpx or more in system memory\n");
		}
		/* (2026-12-12, S2.1) metal_mixed_sizes=1: a render pass whose attachments differ in size -- Metal's own
		 * (MTLRenderPass.h: renderTargetWidth "must be smaller than or equal to the minimum width of all attachments")
		 * -- is drawn over the smallest of them, or over the descriptor's renderTargetWidth x renderTargetHeight when
		 * given and smaller, every attachment bound as it is (air_metal.c rwa_device.mixed_sizes,
		 * HAKIOS_METAL_MIXED_SIZES). Until now such a pass was left out by name: CoreAnimation's variable blur
		 * downsamples into 192x320 .. 6x10 with a 384x640 second attachment bound ("colour attachment 1 is 384x640
		 * and attachment 0 is 6x10", ca_metal_probe --effects, 12-12; 8.3 dB against OpenGL ES). And freedreno renders
		 * a batch whose tiles would reach past the pass's area into a larger attachment in system memory -- its tile
		 * loads and stores are rounded up to 16 x 4 pixels (tools/mesa/metal/fd-mixed-sysmem.patch,
		 * HAKIOS_FDM_MIXED_SYSMEM; metal_fd_trace=1 says which). Read at device_open and freedreno's first batch,
		 * after this. Off by default */
		if ((at = strstr(args, "metal_mixed_sizes=1")) != NULL && (at == args || at[-1] == ' ')) {
			alioth_mixed_sizes = YES;
			if (getenv("HAKIOS_METAL_MIXED_SIZES") == NULL) {
				setenv("HAKIOS_METAL_MIXED_SIZES", "1", 0);
			}
			if (getenv("HAKIOS_FDM_MIXED_SYSMEM") == NULL) {
				setenv("HAKIOS_FDM_MIXED_SYSMEM", "1", 0);
			}
			rw_print("metal_mixed_sizes=1: a pass whose attachments differ in size is drawn over the smallest; "
			    "freedreno renders one whose tiles would reach past it into a larger attachment in system memory\n");
		} else if (getenv("HAKIOS_METAL_MIXED_SIZES") != NULL && getenv("HAKIOS_METAL_MIXED_SIZES")[0] == '1') {
			/* (the same for one program, by its environment -- a probe without a boot of its own; freedreno's half
			 * only if HAKIOS_FDM_MIXED_SYSMEM=1 is in it too) */
			alioth_mixed_sizes = YES;
			rw_print("HAKIOS_METAL_MIXED_SIZES=1 (this program's environment): a pass whose attachments differ in size "
			    "is drawn over the smallest; freedreno's system-memory rule %s\n",
			    getenv("HAKIOS_FDM_MIXED_SYSMEM") != NULL && getenv("HAKIOS_FDM_MIXED_SYSMEM")[0] == '1' ? "on" :
			    "off (HAKIOS_FDM_MIXED_SYSMEM=1 for it)");
		}
		if ((at = strstr(args, "metal_draw_lean=1")) != NULL && (at == args || at[-1] == ' ')) {
			alioth_draw_lean = YES;
			if (getenv("HAKIOS_METAL_DRAW_LEAN") == NULL) {
				setenv("HAKIOS_METAL_DRAW_LEAN", "1", 0);
			}
			rw_print("metal_draw_lean=1: a draw checks and binds again only what can differ from the draw before\n");
		}
		/* (2026-12-22; the default since 12-23) every multisample texture made without UBWC compression,
		 * still tiled (air_metal.c rwa_device.msaa_no_ubwc; rwa_texture_create says why: Yamanote Rush's 4x
		 * scene target came out as noise wherever it went through memory, and right without UBWC).
		 * metal_msaa_ubwc=1 (HAKIOS_METAL_MSAA_UBWC=1): compressed, as before */
		if ((at = strstr(args, "metal_msaa_ubwc=1")) != NULL && (at == args || at[-1] == ' ')) {
			if (getenv("HAKIOS_METAL_MSAA_UBWC") == NULL) {
				setenv("HAKIOS_METAL_MSAA_UBWC", "1", 0);
			}
			rw_print("metal_msaa_ubwc=1: multisample textures are made with UBWC compression, as before "
			    "2026-12-23\n");
		}
		alioth_visibility_pass = !bootarg_off(args, "metal_visibility_pass");
		if (bootarg_off(args, "metal_flat_first")) {
			setenv("HAKIOS_METAL_FLAT_FIRST", "0", 0);
		}
		if (bootarg_off(args, "metal_compute_views")) {
			setenv("HAKIOS_METAL_COMPUTE_VIEWS", "0", 0);
		}
		/* metal_isam_ssbo=1: a 16- or 32-bit load from a `device const` buffer goes through the texture cache (ir3's
		 * isam), not past it (ldib), in a stage that writes no device buffer (air_to_nir.c sample_read_only_buffers)
		 * and is not the worse for it (tools/mesa/metal/ir3-without-isam.patch), and freedreno flushes and invalidates
		 * that cache before the next such stage of a batch when a shader of the batch wrote memory
		 * (fd6-write-before-isam.patch). HAKIOS_METAL_ISAM_SSBO for both, read at the first translation and the first
		 * draw or dispatch, after this. Part of the translation cache's key. Off by default: made for scattered reads
		 * of large tables (System Check's metal.read.price) */
		if ((at = strstr(args, "metal_isam_ssbo=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_METAL_ISAM_SSBO") == NULL) {
			setenv("HAKIOS_METAL_ISAM_SSBO", "1", 0);
			rw_print("metal_isam_ssbo=1: loads from read-only device buffers may go through the texture cache\n");
		}
		/* Restore the former 64-byte check on FD650 device buffer offsets. */
		if (bootarg_off(args, "metal_ssbo_dword")) {
			setenv("HAKIOS_METAL_SSBO_DWORD", "0", 0);
		}
		/* (2026-12-23, Yamanote Rush's title screen) a render pipeline's vertex outputs linked to its fragment
		 * inputs by the name both stages give them, as Metal links them (air_metal.c link_varyings_by_name):
		 * a fragment stage that skips one of the vertex outputs read the next one in its place -- Unity's UI
		 * clipped by a RectMask2D took the world position for its mask and was drawn with alpha 0. THE DEFAULT
		 * since 12-23 (the owner saw the title's Start Training label and the hints come back on the phone).
		 * metal_link_names=0 (HAKIOS_METAL_LINK_NAMES=0): each stage's own numbering, as before */
		if (bootarg_off(args, "metal_link_names")) {
			if (getenv("HAKIOS_METAL_LINK_NAMES") == NULL) {
				setenv("HAKIOS_METAL_LINK_NAMES", "0", 0);
			}
			rw_print("metal_link_names=0: each stage numbers its varyings in its own order, as before 2026-12-23\n");
		}
		/* (2026-12-23, Yamanote Rush's frame rate) metal_draw_phases=1: one draw's processor time by phase,
		 * a "stats: draw phases:" line every 2 s (alioth_phases_commit says what is timed), the library's own
		 * phases by HAKIOS_METAL_DRAW_PHASES=1 (air_metal.c rwa_device.draw_phases), read at device_open,
		 * after this. A diagnostic, off by default */
		if ((at = strstr(args, "metal_draw_phases=1")) != NULL && (at == args || at[-1] == ' ')) {
			alioth_draw_phases = YES;
			if (getenv("HAKIOS_METAL_DRAW_PHASES") == NULL) {
				setenv("HAKIOS_METAL_DRAW_PHASES", "1", 0);
			}
			rw_print("metal_draw_phases=1: one draw's processor time by phase, a line every 2 s\n");
		}
		/* (11-21) metal_upload=1: -replaceRegion:'s copy outside the library's lock (locked_texture_write) */
		if ((at = strstr(args, "metal_upload=1")) != NULL && (at == args || at[-1] == ' ')) {
			metal_upload_split = true;
			rw_print("metal_upload=1: texture writes copy their bytes outside the library's lock\n");
		}
		/* (2026-12-23) metal_draw_trace=N / =file: one frame's draw list (alioth_trace_setup above says why) */
		alioth_trace_setup(args);
		if ((at = strstr(args, "metal_fd_debug=")) != NULL) {
			char flags[64];
			size_t n = 0;

			at += strlen("metal_fd_debug=");
			while (n + 1 < sizeof(flags) && at[n] != '\0' && at[n] != ' ') {
				flags[n] = at[n];
				n++;
			}
			flags[n] = '\0';
			if (n != 0 && getenv("FD_MESA_DEBUG") == NULL) {
				setenv("FD_MESA_DEBUG", flags, 0);
				/* (11-17) and what freedreno then says (mesa_log: "perf" is "recompiling at draw time", a stall's
				 * reason, ...) to the console as rw_print's sentences: an application's stderr goes nowhere */
				setenv("MESA_LOG_FILE", "/dev/console", 0);
				rw_print("metal_fd_debug=%s: freedreno's FD_MESA_DEBUG for this process (a test road), its log to "
				         "the console\n", flags);
			}
		}
		/* (2026-12-24) boot-args metal_fd_magic=NAME=VALUE[:NAME=VALUE...] and metal_fd_regs=0xREG=VALUE[:...] (test roads
		 * for Yamanote Rush's GPU hang, tools/mesa/metal/fd-hakios-regs.patch): the GPU's "magic" register values replaced
		 * by name (HAKIOS_FD_MAGIC; PC_POWER_CNTL, PC_MODE_CNTL, VPC_DBG_ECO_CNTL, ...) and registers written last in every
		 * command stream's static state (HAKIOS_FD_REGS); freedreno's log of each replaced value to the console */
		{
			static const char *const roads[][2] = {
				{ "metal_fd_magic=", "HAKIOS_FD_MAGIC" },
				{ "metal_fd_regs=", "HAKIOS_FD_REGS" },
			};

			for (unsigned r = 0; r < sizeof(roads) / sizeof(roads[0]); r++) {
				char value[160];
				size_t n = 0;

				if ((at = strstr(args, roads[r][0])) == NULL || (at != args && at[-1] != ' ')) {
					continue;
				}
				at += strlen(roads[r][0]);
				while (n + 1 < sizeof(value) && at[n] != '\0' && at[n] != ' ') {
					value[n] = at[n];
					n++;
				}
				value[n] = '\0';
				if (n != 0 && getenv(roads[r][1]) == NULL) {
					setenv(roads[r][1], value, 0);
					setenv("MESA_LOG_FILE", "/dev/console", 0);
					rw_print("%s%s: %s for this process (a test road)\n", roads[r][0], value, roads[r][1]);
				}
			}
		}
		/* (2026-12-23) boot-arg metal_ir3_debug=FLAGS (a test road): the shader compiler's own IR3_SHADER_DEBUG for this
		 * process, e.g. nopreamble (no shader preamble: what a draw computes once for all its pixels is computed by each
		 * again), nouboopt, nofp16, spillall. Yamanote Rush's GPU hang leaves the shader processors' waves resident with
		 * no ALU work and nothing waiting on memory; a preamble's waves wait for its first wave -- this turns preambles
		 * off to see. ir3's disk cache keys its entries on these flags, the library's translation cache is before ir3 */
		if ((at = strstr(args, "metal_ir3_debug=")) != NULL && (at == args || at[-1] == ' ')) {
			char flags[64];
			size_t n = 0;

			at += strlen("metal_ir3_debug=");
			while (n + 1 < sizeof(flags) && at[n] != '\0' && at[n] != ' ') {
				flags[n] = at[n];
				n++;
			}
			flags[n] = '\0';
			if (n != 0 && getenv("IR3_SHADER_DEBUG") == NULL) {
				setenv("IR3_SHADER_DEBUG", flags, 0);
				rw_print("metal_ir3_debug=%s: the shader compiler's IR3_SHADER_DEBUG for this process (a test road)\n",
				    flags);
			}
		}
		/* (2026-12-23) boot-arg metal_fs_dbl_max=N (off): a fragment shader runs 128 threads wide only when twice its
		 * register footprint fits in N vec4 (Mesa: the whole file, 64 on the A650), else 64 wide -- ir3's
		 * HAKIOS_IR3_FS_DBL_MAX (tools/mesa/metal/ir3-fs-dbl-max.patch, keyed in its disk cache). Yamanote Rush's scene
		 * shader has a 32-vec4 footprint: at 128 wide one wave needs the whole register file, and the game's GPU hang
		 * is fragment waves that never start while the vertex side waits on them. 48: any shader over 24 vec4 single */
		if ((at = strstr(args, "metal_fs_dbl_max=")) != NULL && (at == args || at[-1] == ' ')) {
			unsigned long n = strtoul(at + strlen("metal_fs_dbl_max="), NULL, 10);

			if (n >= 2 && n <= 1024 && getenv("HAKIOS_IR3_FS_DBL_MAX") == NULL) {
				char v[16];

				snprintf(v, sizeof(v), "%lu", n);
				setenv("HAKIOS_IR3_FS_DBL_MAX", v, 0);
				rw_print("metal_fs_dbl_max=%lu: a fragment shader over %lu vec4 runs 64 threads wide (a test road)\n", n,
				    n / 2);
			}
		}
		/* (2027-01-02) boot-arg metal_fit_waves=N (off, 1-8): a fragment shader that runs 128 wide and misses room for a
		 * second wave by little is scheduled for fewer registers, and spills what is still over, by N vec4 at the most --
		 * ir3's HAKIOS_IR3_FIT_WAVES (tools/mesa/metal/ir3-waves-fit.patch, keyed in its disk cache). Yamanote Rush's
		 * scene shader: 32 registers -> 16 */
		if ((at = strstr(args, "metal_fit_waves=")) != NULL && (at == args || at[-1] == ' ') && at[16] >= '1' &&
		    at[16] <= '8' && getenv("HAKIOS_IR3_FIT_WAVES") == NULL) {
			char v[2] = { at[16], '\0' };

			setenv("HAKIOS_IR3_FIT_WAVES", v, 0);
			rw_print("metal_fit_waves=%s: fragment shaders kept to the registers that let two waves in\n", v);
		}
		/* (2026-12-24) boot-arg metal_fs_end_nops=N (off, 1-256): N nops before every fragment shader's end -- ir3's
		 * HAKIOS_IR3_FS_END_NOPS (tools/mesa/metal/ir3-fs-end-nops.patch, keyed in its disk cache). Mesa issue 16389
		 * ("[Turnip/A650] Hangs in several games") found ~30 there stopped its hangs; a test road for Yamanote Rush's */
		if ((at = strstr(args, "metal_fs_end_nops=")) != NULL && (at == args || at[-1] == ' ')) {
			unsigned long n = strtoul(at + strlen("metal_fs_end_nops="), NULL, 10);

			if (n >= 1 && n <= 256 && getenv("HAKIOS_IR3_FS_END_NOPS") == NULL) {
				char v[16];

				snprintf(v, sizeof(v), "%lu", n);
				setenv("HAKIOS_IR3_FS_END_NOPS", v, 0);
				rw_print("metal_fs_end_nops=%lu: %lu nops before every fragment shader's end (a test road)\n", n, n);
			}
		}
		/* (2026-12-24) boot-arg metal_fd_nonpos_pad=1 (off): VPC_CNTL_0's NUMNONPOSVAR one vec4 more when the fragment
		 * shader's varyings take an odd number of vec4 slots -- gallium's HAKIOS_FD_NONPOS_PAD
		 * (tools/mesa/metal/fd6-nonpos-pad.patch), upstream Turnip's a7xx gen1/gen2 quirk QCTDD08049535 (varying
		 * storage alloc/dealloc goes wrong without it); a test road for Yamanote Rush's vertex <-> fragment deadlock */
		if ((at = strstr(args, "metal_fd_nonpos_pad=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_FD_NONPOS_PAD") == NULL) {
			setenv("HAKIOS_FD_NONPOS_PAD", "1", 0);
			rw_print("metal_fd_nonpos_pad=1: NUMNONPOSVAR padded by a vec4 when a fragment shader's varyings take an "
			    "odd number of vec4 slots (a test road)\n");
		}
		/* (2026-12-24) boot-arg metal_fs_switch_label=N (off, 1-1024; upstream's value 42): once a fragment shader of N
		 * or more instrlen units has been drawn with, two LABEL events before every later program switch -- gallium's
		 * HAKIOS_FD_FS_SWITCH_LABEL (tools/mesa/metal/fd6-switch-label.patch), upstream MR !47656's A650 workaround (a
		 * shader processor can keep an earlier fragment shader's code and constants at a program switch); a test road */
		if ((at = strstr(args, "metal_fs_switch_label=")) != NULL && (at == args || at[-1] == ' ')) {
			unsigned long n = strtoul(at + strlen("metal_fs_switch_label="), NULL, 10);

			if (n >= 1 && n <= 1024 && getenv("HAKIOS_FD_FS_SWITCH_LABEL") == NULL) {
				char v[16];

				snprintf(v, sizeof(v), "%lu", n);
				setenv("HAKIOS_FD_FS_SWITCH_LABEL", v, 0);
				setenv("MESA_LOG_FILE", "/dev/console", 0);   /* its confirmation is a mesa_logi: stderr goes nowhere */
				rw_print("metal_fs_switch_label=%lu: two LABEL events before every program switch once a fragment "
				    "shader of %lu or more instrlen units has been drawn with (a test road)\n", n, n);
			}
		}
		/* (2026-12-24) boot-arg metal_fd_syncdraw=1 (off; a diagnostic, slow): a CP_WAIT_FOR_IDLE after every draw --
		 * gallium's HAKIOS_FD_SYNCDRAW (the same patch), Turnip's TU_DEBUG=syncdraw: does the hang need two draws in
		 * flight? */
		if ((at = strstr(args, "metal_fd_syncdraw=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_FD_SYNCDRAW") == NULL) {
			setenv("HAKIOS_FD_SYNCDRAW", "1", 0);
			setenv("MESA_LOG_FILE", "/dev/console", 0);
			rw_print("metal_fd_syncdraw=1: a wait for idle after every draw (a diagnostic)\n");
		}
		/* (2026-12-24) a CP_WAIT_FOR_IDLE before every draw whose program changes, ON by default -- gallium's
		 * HAKIOS_FD_SYNC_PROG (tools/mesa/metal/fd6-syncprog.patch): two draws of different programs never on the GPU
		 * together. Yamanote Rush's GPU hang (a vertex <-> fragment deadlock) needs that: with it the game played 30
		 * minutes without a hang, where it hung 1-5 times in 30 minutes, at the same frame rate. metal_fd_sync_prog=0
		 * (HAKIOS_FD_SYNC_PROG=0): no wait, as before */
		if (bootarg_off(args, "metal_fd_sync_prog") && getenv("HAKIOS_FD_SYNC_PROG") == NULL) {
			setenv("HAKIOS_FD_SYNC_PROG", "0", 0);
			setenv("MESA_LOG_FILE", "/dev/console", 0);
			rw_print("metal_fd_sync_prog=0: no wait for idle before a draw whose program changes (as before 12-24)\n");
		}
		/* (2027-01-02) the GPU's coarse depth test (LRZ) for 32-bit depth too, ON by default -- gallium's HAKIOS_FD_LRZ_Z32
		 * (tools/mesa/metal/fd6-lrz-z32.patch). Mesa leaves those formats out, and they are what Metal applications use:
		 * in Yamanote Rush nothing that is hidden was ever left out, and each such pixel ran the scene's shader of some
		 * 8,500 instructions. 15 -> 19 frames a second. metal_fd_lrz_z32=0 (HAKIOS_FD_LRZ_Z32=0): not, as before */
		if (bootarg_off(args, "metal_fd_lrz_z32") && getenv("HAKIOS_FD_LRZ_Z32") == NULL) {
			setenv("HAKIOS_FD_LRZ_Z32", "0", 0);
			setenv("MESA_LOG_FILE", "/dev/console", 0);
			rw_print("metal_fd_lrz_z32=0: no coarse depth test for 32-bit depth buffers (as before 2027-01-02)\n");
		}
		/* (2026-12-24) boot-arg metal_vs_end_nops=N (off, 1-256): N nops before every vertex shader's end -- ir3's
		 * HAKIOS_IR3_VS_END_NOPS (tools/mesa/metal/ir3-vs-nops-noei.patch, keyed in its disk cache); the Qualcomm
		 * driver's "VS instruction count at least 64" (Mesa issue 16389); a test road */
		if ((at = strstr(args, "metal_vs_end_nops=")) != NULL && (at == args || at[-1] == ' ')) {
			unsigned long n = strtoul(at + strlen("metal_vs_end_nops="), NULL, 10);

			if (n >= 1 && n <= 256 && getenv("HAKIOS_IR3_VS_END_NOPS") == NULL) {
				char v[16];

				snprintf(v, sizeof(v), "%lu", n);
				setenv("HAKIOS_IR3_VS_END_NOPS", v, 0);
				setenv("MESA_LOG_FILE", "/dev/console", 0);
				rw_print("metal_vs_end_nops=%lu: %lu nops before every vertex shader's end (a test road)\n", n, n);
			}
		}
		/* (2026-12-24) boot-arg metal_ir3_no_ei=1 (off): no (ei) in fragment shaders, their varying storage released at
		 * their end -- ir3's HAKIOS_IR3_NO_EI (same patch, keyed in its disk cache); a test road for the VPC deadlock */
		if ((at = strstr(args, "metal_ir3_no_ei=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_IR3_NO_EI") == NULL) {
			setenv("HAKIOS_IR3_NO_EI", "1", 0);
			setenv("MESA_LOG_FILE", "/dev/console", 0);
			rw_print("metal_ir3_no_ei=1: no (ei) in fragment shaders (a test road)\n");
		}
		/* (2026-12-24) boot-args metal_fd_lrzfb=N (off, 0-4), metal_fd_ccu_once=1 and metal_fd_mv_track=1 (off): three
		 * places where gallium and Turnip program the A650 differently -- the rendering pass's LRZ feedback mask in
		 * GRAS/RB_BIN_CONTROL (gallium 2, Turnip 3), RB_CCU_CNTL once per pass instead of at every tile (upstream
		 * gallium since 2025-11), PC_MULTIVIEW_CNTL through CP_REG_WRITE's UNK_EVENT_WRITE tracker (Turnip and the blob)
		 * -- gallium's HAKIOS_FD_LRZFB / HAKIOS_FD_CCU_ONCE / HAKIOS_FD_MV_TRACK (tools/mesa/metal/fd6-tile-roads.patch);
		 * test roads for Yamanote Rush's GPU hang, each confirmed by a mesa_logi line on the console */
		if ((at = strstr(args, "metal_fd_lrzfb=")) != NULL && (at == args || at[-1] == ' ') &&
		    at[strlen("metal_fd_lrzfb=")] >= '0' && at[strlen("metal_fd_lrzfb=")] <= '4' &&
		    getenv("HAKIOS_FD_LRZFB") == NULL) {
			char v[2] = { at[strlen("metal_fd_lrzfb=")], '\0' };

			setenv("HAKIOS_FD_LRZFB", v, 0);
			setenv("MESA_LOG_FILE", "/dev/console", 0);
			rw_print("metal_fd_lrzfb=%s: the rendering pass's LRZ feedback mask is %s (a test road)\n", v, v);
		}
		if ((at = strstr(args, "metal_fd_ccu_once=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_FD_CCU_ONCE") == NULL) {
			setenv("HAKIOS_FD_CCU_ONCE", "1", 0);
			setenv("MESA_LOG_FILE", "/dev/console", 0);
			rw_print("metal_fd_ccu_once=1: RB_CCU_CNTL once per pass, not at every tile (a test road)\n");
		}
		if ((at = strstr(args, "metal_fd_mv_track=1")) != NULL && (at == args || at[-1] == ' ') &&
		    getenv("HAKIOS_FD_MV_TRACK") == NULL) {
			setenv("HAKIOS_FD_MV_TRACK", "1", 0);
			setenv("MESA_LOG_FILE", "/dev/console", 0);
			rw_print("metal_fd_mv_track=1: PC_MULTIVIEW_CNTL through CP_REG_WRITE's event tracker (a test road)\n");
		}
		/* (2026-12-23) boot-arg metal_ir3_stats=1 (off, a diagnostic): ir3 says every program it gives out -- compiled or
		 * from its disk cache -- on the console as an `ir3[NAME PID]:` line: stage, name, instructions, register
		 * footprint, branch stack and the thread size it runs at (tools/mesa/metal/ir3-stats-line.patch,
		 * HAKIOS_IR3_STATS). Which programs run 128 wide was only to be read from an hkdrm_rd capture before. Nothing
		 * compiled changes */
		if ((at = strstr(args, "metal_ir3_stats=1")) != NULL && (at == args || at[-1] == ' ') &&
		    (at[strlen("metal_ir3_stats=1")] == '\0' || at[strlen("metal_ir3_stats=1")] == ' ') &&
		    getenv("HAKIOS_IR3_STATS") == NULL) {
			setenv("HAKIOS_IR3_STATS", "1", 0);
			rw_print("metal_ir3_stats=1: a line for every program the shader compiler gives out (ir3[...] lines)\n");
		}
	}
	mesa.handle = dlopen("/redwood/lib/libhakios.air.dylib", RTLD_NOW);
	if (mesa.handle == NULL) {
		rw_print("no compiler library: %s\n", dlerror());
		return false;
	}
	*(void **)&mesa.device_open = dlsym(mesa.handle, "rwa_device_open");
	*(void **)&mesa.device_close = dlsym(mesa.handle, "rwa_device_close");
	*(void **)&mesa.device_name = dlsym(mesa.handle, "rwa_device_name");
	*(void **)&mesa.buffer_create = dlsym(mesa.handle, "rwa_buffer_create");
	*(void **)&mesa.buffer_map = dlsym(mesa.handle, "rwa_buffer_map");
	*(void **)&mesa.buffer_size = dlsym(mesa.handle, "rwa_buffer_size");
	*(void **)&mesa.buffer_destroy = dlsym(mesa.handle, "rwa_buffer_destroy");
	*(void **)&mesa.compute_create = dlsym(mesa.handle, "rwa_compute_create");
	*(void **)&mesa.compute_destroy = dlsym(mesa.handle, "rwa_compute_destroy");
	*(void **)&mesa.texture_create = dlsym(mesa.handle, "rwa_texture_create");
	*(void **)&mesa.texture_create_tile_only = dlsym(mesa.handle, "rwa_texture_create_tile_only");
	*(void **)&alioth_pipeline_times = dlsym(mesa.handle, "rwa_device_pipeline_times");
	*(void **)&alioth_pipeline_modules = dlsym(mesa.handle, "rwa_device_pipeline_modules");
	*(void **)&alioth_translation_times = dlsym(mesa.handle, "rwa_translation_times");
	*(void **)&alioth_translation_disk = dlsym(mesa.handle, "rwa_translation_disk");
	*(void **)&alioth_bind_counts = dlsym(mesa.handle, "rwa_device_bind_counts");   /* (2026-12-09, W10 P0.3) */
	*(void **)&alioth_refusal_counts = dlsym(mesa.handle, "rwa_refusal_counts");    /* (2026-12-10, W10 P7.1) */
	*(void **)&alioth_render_kinds = dlsym(mesa.handle, "rwa_device_render_kinds");    /* (2026-12-12, S2.0 d) */
	*(void **)&alioth_draw_phase_counts = dlsym(mesa.handle, "rwa_device_draw_phases");     /* (2026-12-23) */
	*(void **)&mesa.texture_write = dlsym(mesa.handle, "rwa_texture_write");
	*(void **)&mesa.texture_write_begin = dlsym(mesa.handle, "rwa_texture_write_begin");
	*(void **)&mesa.texture_write_copy = dlsym(mesa.handle, "rwa_texture_write_copy");
	*(void **)&mesa.texture_write_end = dlsym(mesa.handle, "rwa_texture_write_end");
	*(void **)&mesa.texture_read = dlsym(mesa.handle, "rwa_texture_read");
	*(void **)&mesa.depth_read = dlsym(mesa.handle, "rwa_depth_read");
	*(void **)&mesa.texture_destroy = dlsym(mesa.handle, "rwa_texture_destroy");
	*(void **)&mesa.sampler_create = dlsym(mesa.handle, "rwa_sampler_create");
	*(void **)&mesa.sampler_destroy = dlsym(mesa.handle, "rwa_sampler_destroy");
	*(void **)&mesa.dispatch = dlsym(mesa.handle, "rwa_dispatch");
	/* The argument-buffer calls, looked up but NOT required, for the reason drawing is
	 * not required: a library without them is a real state of this work, and the
	 * encoder says so when an application asks for one rather than the driver refusing
	 * to load. What must not happen is answering an encoder and then binding nothing,
	 * so -newArgumentEncoder... checks for these before it makes one. */
	*(void **)&mesa.dispatch_buffers = dlsym(mesa.handle, "rwa_dispatch_buffers");
	*(void **)&mesa.dispatch_base = dlsym(mesa.handle, "rwa_dispatch_base");
	*(void **)&mesa.compute_grid_split_ok = dlsym(mesa.handle, "rwa_compute_grid_split_ok");
	*(void **)&mesa.dispatch_grid = dlsym(mesa.handle, "rwa_dispatch_grid");
	*(void **)&mesa.module_argbufs = dlsym(mesa.handle, "rwa_module_argbufs");
	*(void **)&mesa.argbuf_encode_buffer = dlsym(mesa.handle, "rwa_argbuf_encode_buffer");
	*(void **)&mesa.argbuf_encode_texture = dlsym(mesa.handle, "rwa_argbuf_encode_texture");
	*(void **)&mesa.argbuf_encode_sampler = dlsym(mesa.handle, "rwa_argbuf_encode_sampler");
	*(void **)&mesa.argbuf_encoded_members = dlsym(mesa.handle,
						       "rwa_argbuf_encoded_members");
	/* Drawing is looked up but not required: a compiler library that can compute and not
	 * yet draw is a real state of this work, and the driver says so when asked to draw
	 * rather than refusing to exist. */
	*(void **)&mesa.render_create = dlsym(mesa.handle, "rwa_render_create");
	*(void **)&mesa.render_destroy = dlsym(mesa.handle, "rwa_render_destroy");
	*(void **)&mesa.render_draw = dlsym(mesa.handle, "rwa_render_draw");
	*(void **)&mesa.render_clear = dlsym(mesa.handle, "rwa_render_clear");
	*(void **)&mesa.split_zs_begin = dlsym(mesa.handle, "rwa_split_zs_begin");
	*(void **)&mesa.split_zs_finish = dlsym(mesa.handle, "rwa_split_zs_finish");
	/* Depth likewise: a library that can draw and not test depth is a real state of
	 * this work, and -newDepthStencilStateWithDescriptor: says so when it is asked
	 * rather than the driver refusing to load. */
	*(void **)&mesa.depth_stencil_create = dlsym(mesa.handle, "rwa_depth_stencil_create");
	*(void **)&mesa.depth_stencil_destroy = dlsym(mesa.handle, "rwa_depth_stencil_destroy");
	*(void **)&mesa.finish = dlsym(mesa.handle, "rwa_finish");
	*(void **)&mesa.compute_threadgroup_bytes = dlsym(mesa.handle, "rwa_compute_set_threadgroup_bytes");
	*(void **)&mesa.compute_threadgroup_bytes_at = dlsym(mesa.handle, "rwa_compute_set_threadgroup_bytes_at");
	*(void **)&mesa.texture_resolve = dlsym(mesa.handle, "rwa_texture_resolve");
	*(void **)&mesa.render_arguments = dlsym(mesa.handle, "rwa_render_arguments");
	*(void **)&mesa.compute_arguments = dlsym(mesa.handle, "rwa_compute_arguments");
	*(void **)&mesa.texture_view = dlsym(mesa.handle, "rwa_texture_view");
	*(void **)&mesa.texture_subview = dlsym(mesa.handle, "rwa_texture_subview");
	*(void **)&mesa.texture_mipmaps = dlsym(mesa.handle, "rwa_texture_mipmaps");
	*(void **)&mesa.draw_features = dlsym(mesa.handle, "rwa_draw_features");
	if (fd_trace) {
		void (*set_trace)(void (*)(const char *)) = (void (*)(void (*)(const char *)))dlsym(mesa.handle, "rwa_set_trace");

		if (set_trace != NULL) {
			set_trace(alioth_fd_trace_line);
			rw_print("metal_fd_trace=1: freedreno's lines for batches resolved in the tiles follow (a test)\n");
		}
	}
	*(void **)&mesa.buffer_copy = dlsym(mesa.handle, "rwa_buffer_copy");
	*(void **)&mesa.buffer_fill = dlsym(mesa.handle, "rwa_buffer_fill");
	*(void **)&mesa.texture_copy = dlsym(mesa.handle, "rwa_texture_copy");
	*(void **)&mesa.buffer_wait = dlsym(mesa.handle, "rwa_buffer_wait");
	*(void **)&mesa.flush = dlsym(mesa.handle, "rwa_flush");
	*(void **)&mesa.fence_wait = dlsym(mesa.handle, "rwa_fence_wait");
	*(void **)&mesa.fence_peek = dlsym(mesa.handle, "rwa_fence_peek");
	*(void **)&mesa.fence_wait_times = dlsym(mesa.handle, "rwa_fence_wait_times");
	*(void **)&mesa.submit_mark = dlsym(mesa.handle, "rwa_submit_mark");
	*(void **)&mesa.texture_swizzle = dlsym(mesa.handle, "rwa_texture_swizzle");
	*(void **)&mesa.texture_discard = dlsym(mesa.handle, "rwa_texture_discard");
	*(void **)&mesa.texture_zero = dlsym(mesa.handle, "rwa_texture_zero");      /* (2026-12-22, metal_zero_new) */
	*(void **)&mesa.texture_aspect_read = dlsym(mesa.handle, "rwa_texture_aspect_read");   /* (2026-12-23) */
	*(void **)&mesa.texture_aspect_write = dlsym(mesa.handle, "rwa_texture_aspect_write");
	*(void **)&mesa.texture_ubwc_clear = dlsym(mesa.handle, "rwa_texture_ubwc_clear");
	*(void **)&mesa.query_begin = dlsym(mesa.handle, "rwa_query_begin");
	*(void **)&mesa.query_end = dlsym(mesa.handle, "rwa_query_end");
	*(void **)&mesa.query_result = dlsym(mesa.handle, "rwa_query_result");
	*(void **)&mesa.query_destroy = dlsym(mesa.handle, "rwa_query_destroy");
	*(void **)&mesa.render_create_fc = dlsym(mesa.handle, "rwa_render_create_fc");     /* (2026-12-14, S2.5) */
	*(void **)&mesa.compute_create_fc = dlsym(mesa.handle, "rwa_compute_create_fc");
	if (mesa.device_open == NULL || mesa.compute_create == NULL || mesa.dispatch == NULL ||
	    mesa.texture_create == NULL || mesa.sampler_create == NULL) {
		/* rwa_dispatch's arguments changed when textures were added to the contract, so
		 * an older library would be called with the wrong shape of argument and do
		 * something arbitrary. Refusing it outright is the only safe reading of a
		 * missing rwa_texture_create. */
		rw_print("the compiler library is missing calls the contract names, "
		         "so it is older than this driver and will not be used\n");
		dlclose(mesa.handle);
		mesa.handle = NULL;
		return false;
	}
	/* (the K40's) every call that touches the context, under the one lock (alioth_gpu says why) */
	GPU_LOCK_WRAP(device_open);
	GPU_LOCK_WRAP(device_close);
	GPU_LOCK_WRAP(buffer_create);
	GPU_LOCK_WRAP(buffer_destroy);
	GPU_LOCK_WRAP(compute_create);
	GPU_LOCK_WRAP(compute_destroy);
	/*
	 * (the K40's, 11-17) NOT texture_create, as texture_from_surface never was: rwa_texture_create asks only the
	 * SCREEN (is_format_supported, resource_create), which Gallium makes thread-safe -- no context state. It was the
	 * lock's longest hold: 60-76 ms making Impeller's full-screen 4x depth/stencil (55 MB from the kernel, zeroed and
	 * made write-combined), and the run thread's commits waited 40-60 ms behind it at every Flutter launch (round b46,
	 * "the library's lock held longest 59.89 ms, for texture_create"). A texture's views, surfaces and uploads are the
	 * context's and stay under the lock.
	 */
	GPU_LOCK_WRAP(texture_write);
	GPU_LOCK_WRAP(texture_read);
	GPU_LOCK_WRAP(depth_read);
	GPU_LOCK_WRAP(texture_destroy);
	GPU_LOCK_WRAP(sampler_create);
	GPU_LOCK_WRAP(sampler_destroy);
	GPU_LOCK_WRAP(dispatch);
	GPU_LOCK_WRAP(dispatch_buffers);
	GPU_LOCK_WRAP(dispatch_base);   /* (compute_grid_split_ok only reads the pipeline: not wrapped) */
	GPU_LOCK_WRAP(dispatch_grid);
	GPU_LOCK_WRAP(argbuf_encode_buffer);
	GPU_LOCK_WRAP(argbuf_encode_texture);
	GPU_LOCK_WRAP(argbuf_encode_sampler);
	GPU_LOCK_WRAP(render_create);
	GPU_LOCK_WRAP(render_create_fc);        /* (2026-12-14, S2.5) */
	GPU_LOCK_WRAP(compute_create_fc);
	GPU_LOCK_WRAP(render_destroy);
	GPU_LOCK_WRAP(render_draw);
	GPU_LOCK_WRAP(render_clear);
	GPU_LOCK_WRAP(split_zs_begin);
	GPU_LOCK_WRAP(split_zs_finish);
	GPU_LOCK_WRAP(depth_stencil_create);
	GPU_LOCK_WRAP(depth_stencil_destroy);
	GPU_LOCK_WRAP(finish);
	GPU_LOCK_WRAP(compute_threadgroup_bytes);
	GPU_LOCK_WRAP(compute_threadgroup_bytes_at);
	GPU_LOCK_WRAP(texture_resolve);
	GPU_LOCK_WRAP(texture_view);
	GPU_LOCK_WRAP(texture_subview);
	GPU_LOCK_WRAP(texture_mipmaps);
	GPU_LOCK_WRAP(buffer_copy);
	GPU_LOCK_WRAP(buffer_fill);
	GPU_LOCK_WRAP(texture_copy);
	GPU_LOCK_WRAP(buffer_wait);
	GPU_LOCK_WRAP(flush);
	GPU_LOCK_WRAP(texture_swizzle);
	GPU_LOCK_WRAP(texture_discard);
	GPU_LOCK_WRAP(texture_zero);    /* (2026-12-22: unlike texture_create it clears through the context) */
	GPU_LOCK_WRAP(texture_aspect_read);     /* (2026-12-23: maps through the context) */
	GPU_LOCK_WRAP(texture_aspect_write);
	GPU_LOCK_WRAP(texture_ubwc_clear);
	GPU_LOCK_WRAP(query_begin);
	GPU_LOCK_WRAP(query_end);
	GPU_LOCK_WRAP(query_result);
	GPU_LOCK_WRAP(query_destroy);
	if (alioth_nocopy_on()) {       /* (12-09: only then does a command buffer's run ask a pipeline's reflection) */
		GPU_LOCK_WRAP(render_arguments);
		GPU_LOCK_WRAP(compute_arguments);
	}
	return true;
}

/*
 * Say a thing once, per place that says it.
 *
 * Every method of this driver that declines to do something is called by a daemon that will
 * call it again on the next frame, so a line per call buries the log that matters and a
 * silent return tells us nothing at all. One line the first time a site is reached is what
 * names the feature the system actually wanted -- which is the whole value of answering
 * "no" instead of being absent: an absent selector aborts the daemon and says nothing, an
 * answer that refuses keeps it running AND leaves its name in the log.
 *
 * And it is flushed, because the measurement says it has to be: searching every log in
 * `logs/` for four different RW_ONCE strings -- the GPU priority, the one ring, the texture
 * view, the resource ID -- finds them **zero** times, while plain printf lines from these
 * same files are in every boot. The processes that reach these sites are the ones that then
 * abort (backboardd aborted 43 times in logs/214841-run.log), and stdio to a console is
 * block-buffered, so a line written and not flushed dies with the process. That is a
 * suspicion with evidence rather than a proof -- the sites may also simply never have been
 * reached -- and the flush is what makes the next boot able to tell the two apart: a line
 * that is now still missing was never reached. One flush per site per process costs nothing;
 * a diagnostic that has never once been seen costs the whole point of writing it.
 */
#define RW_ONCE(...)							\
	do {								\
		static BOOL rw_said_;					\
									\
		if (!rw_said_) {					\
			rw_said_ = YES;					\
			rw_print(__VA_ARGS__);				\
		}							\
	} while (0)

/*
 * A sentence that is true every time it is reached and says nothing new after the first: print
 * it, then only on powers of two, carrying the count. The window server asks this driver for a
 * two-plane YCbCr drawable 862 times in a boot, and 862 identical lines pushed the rest of that
 * boot out of the loader's log, which keeps the first 256 KB and the last megabyte. A refusal
 * that drowns the evidence of what it refused is a worse instrument than a quiet one.
 */
#define RW_AGAIN(...)							\
	do {								\
		static unsigned long rw_times_;				\
		/* (12-09: counted first, then tested -- the old	\
		 * ++n & (n - 1) read n unsequenced, -Wunsequenced) */	\
		unsigned long rw_now_ = ++rw_times_;			\
									\
		if ((rw_now_ & (rw_now_ - 1)) == 0) {			\
			rw_print(__VA_ARGS__);				\
			if (rw_now_ > 1) {				\
				rw_print("  ... and that is the %lu'th "\
					 "time\n", rw_now_);		\
			}						\
		}							\
	} while (0)

/*
 * (2026-12-10, W10 P7.1) LOUD AND HONEST: every feature this driver refuses, or serves short, COUNTED by feature and
 * said once a feature with the call that hit it -- where until now each site said its own sentence once (RW_ONCE)
 * and nothing counted how often an application kept asking. metal_stats=1 says the window's counts on a
 * "stats: refused:" line (with the compiler library's own, rwa_refusal_counts: raster order groups, an alpha factor
 * of SourceAlphaSaturated). Nothing a call does changes by default: a refused encoder call still leaves its work
 * out (or takes the first viewport, or draws one-pixel lines) and goes on. With the existing boot-arg
 * metal_strict=1 a refused ENCODER call also fails its command buffer at that point, Metal's error status with the
 * feature and the call named (AliothMetalRefusal, -aliothRun) -- loud instead of degraded; a refused device call
 * answers nil as before, and a pipeline asking for linked functions is refused.
 */
enum {
	RF_TESSELLATION, RF_ICB, RF_TILE, RF_FUNCTION_TABLES, RF_FUNCTION_POINTERS, RF_MESH, RF_AMPLIFICATION,
	RF_VIEWPORTS, RF_LINE_WIDTH, RF_RAY_TRACING, RF_COUNTERS, RF_N
};
static const char *const alioth_refused_name[RF_N] = {
	"tessellation", "indirect command buffers", "tile shading / imageblocks", "function tables",
	"function pointers (linked functions)", "mesh / object stages", "vertex amplification",
	"viewports / scissors past the first", "line width", "ray tracing", "counter sampling",
};
static uint64_t alioth_refused_all[RF_N], alioth_refused_window[RF_N];
static BOOL alioth_strict(void);

/* `feature` asked for by -[receiver call]: counted, said the first time; YES when metal_strict=1 wants the call to
 * fail (the caller decides how: a command buffer's error, nil, a refused pipeline) */
static BOOL
alioth_refused(unsigned feature, id receiver, SEL call, const char *what)
{
	static unsigned said;
	BOOL strict = alioth_strict();

	__atomic_fetch_add(&alioth_refused_all[feature], 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&alioth_refused_window[feature], 1, __ATOMIC_RELAXED);
	if ((__atomic_fetch_or(&said, 1u << feature, __ATOMIC_RELAXED) & (1u << feature)) == 0) {
		rw_print("refused: %s, first by -[%s %s]: %s (counted, metal_stats=1 says how often; %s)\n",
		    alioth_refused_name[feature], receiver != nil ? object_getClassName(receiver) : "?",
		    call != NULL ? sel_getName(call) : "?", what,
		    strict ? "metal_strict=1: the call fails" : "metal_strict=1 would fail the call");
	}
	return strict;
}

/* metal_stats=1's window: what was refused in it, by feature (and how many in the process), and the library's own
 * (rwa_refusal_counts: raster order groups, an alpha factor of SourceAlphaSaturated) since the last window */
static void
alioth_refused_line(void)
{
	static uint64_t library_last[RC_N];
	char line[900];
	size_t used = 0;

	for (unsigned i = 0; i < RF_N; i++) {
		uint64_t w = __atomic_exchange_n(&alioth_refused_window[i], 0, __ATOMIC_RELAXED);

		if (w != 0 && used < sizeof(line) - 96) {
			used += (size_t)snprintf(line + used, sizeof(line) - used, "%s%s %llu (%llu so far)", used ? ", " : "",
			    alioth_refused_name[i], (unsigned long long)w,
			    (unsigned long long)__atomic_load_n(&alioth_refused_all[i], __ATOMIC_RELAXED));
		}
	}
	if (alioth_refusal_counts != NULL) {
		static const char *const library_name[RC_N] = {
			"raster order groups (translated without the ordering)", "raster order groups (pipelines refused)",
			"an alpha factor of SourceAlphaSaturated (pipelines refused)",
			"an alpha factor of SourceAlphaSaturated (built as it is, metal_blend_probe=1)",
			"an alpha factor of SourceAlphaSaturated (built as One, metal_blend_satalpha=1)",
		};
		uint64_t now[RC_N] = { 0 };

		alioth_refusal_counts(now, RC_N);
		for (unsigned i = 0; i < RC_N; i++) {
			if (now[i] != library_last[i] && used < sizeof(line) - 120) {
				used += (size_t)snprintf(line + used, sizeof(line) - used, "%s%s %llu (%llu so far)",
				    used ? ", " : "", library_name[i], (unsigned long long)(now[i] - library_last[i]),
				    (unsigned long long)now[i]);
			}
			library_last[i] = now[i];
		}
	}
	if (used != 0) {
		rw_print("stats: refused: %s\n", line);
	}
}

/*
 * (2026-12-10, W10 P7.1) boot-arg metal_honest_caps=1, off by default: the device's answers say what this driver
 * does, not what a GPU family would promise or what a placeholder said. Each answer it changes is written where it is
 * given (AliothMetalDevice, "HONEST CAPS"); work/out/w10/metal-caps.md lists every query, its answer today and with
 * this, and System Check's metal.caps reads them on the phone. Off: every answer as before. Asked once.
 */
static BOOL
alioth_honest_caps(void)
{
	static dispatch_once_t once;
	static BOOL honest;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		/* (12-10) a DEFAULT now: metal_honest_caps=0 turns it off */
		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0)
			args[0] = '\0';
		honest = !bootarg_off(args, "metal_honest_caps");
		if (honest) {
			rw_print("metal_honest_caps=1: families and feature sets past Apple2 / iOS_GPUFamily2_v5, tessellation, "
			         "imageblocks, raster order groups, function pointers, dynamic libraries, ray tracing, "
			         "barycentrics, BC textures, counters, sparse tiles and extra viewports answer NO; memory answers "
			         "are this process's own counts\n");
		}
	});
	return honest;
}

/*
 * (2026-12-10, W10 P7.1) What this process's Metal resources hold, counted whatever any switch says: [0] buffers'
 * bytes (their length -- a no-copy mirror's GPU copy too), [1] textures' (an ESTIMATE from the shape, as
 * -heapTextureSizeAndAlignWithDescriptor: makes it: texel bytes over every level, face, slice and sample, 4 bytes a
 * texel for a compressed format; the Adreno's tile and UBWC padding is not in it). A texture over an IOSurface and a
 * view are not counted: that memory is the surface's or the parent's. metal_honest_caps=1's currentAllocatedSize.
 */
static uint64_t alioth_allocated[2];
static NSUInteger alioth_texel_bytes(NSUInteger format);

static uint64_t
alioth_shape_bytes(const struct rwa_texture_shape *s)
{
	uint64_t texel = alioth_texel_bytes(s->pixel_format), total = 0;
	uint64_t faces = (s->type == MTLTextureTypeCube || s->type == MTLTextureTypeCubeArray) ? 6 : 1;

	if (texel == 0) {
		texel = 4;
	}
	for (unsigned level = 0; level < MAX(s->mip_levels, 1u) && level < 32; level++) {
		total += (uint64_t)MAX(s->width >> level, 1u) * MAX(s->height >> level, 1u) * MAX(s->depth >> level, 1u) * texel;
	}
	return total * MAX(s->array_length, 1u) * faces * MAX(s->sample_count, 1u);
}

/*
 * (2026-12-22, issue #11) boot-arg metal_memoryless_pool=1, off by default: A MEMORYLESS TEXTURE'S MEMORY KEPT FOR THE
 * NEXT ONE OF ITS SHAPE. A memoryless texture is given memory at its first real use (-mesaTexture, metal_lazy_memoryless)
 * and gave it back at -dealloc. Apple Maps makes a 4x multisample 1125x2436 colour target and its depth/stencil
 * (MTLPixelFormatBGRA8Unorm_sRGB 81 and Depth32Float_Stencil8 260, memoryless) again and again -- what costs nothing on
 * Apple's GPU -- and here each was a new allocation of the GPU's memory from the kernel, ~42 MB for the colour one alone:
 * the "stats: ca:" line's "memoryless textures given memory so far" (a running total, never given back) went from 2,927
 * to 141,472 MB in a few minutes of Maps (issue #11). With the switch, the memory of one that goes is kept here, up to
 * ALIOTH_MLPOOL_SLOTS of them and ALIOTH_MLPOOL_BYTES (counted as alioth_shape_bytes counts, every sample: an upper
 * bound for a tile-only depth texture, which has one), and the next memoryless texture of the same device, the same shape
 * (format, type, size, levels, samples, usage) and the same kind of memory (tile-only or not) takes it instead of new
 * memory. Its old contents are let go of first (rwa_texture_discard: nothing is restored from it into the tiles) -- a
 * memoryless texture's contents are undefined at the start of a pass anyway, and Metal lets nothing load them.
 *
 * Why that is safe: a texture's -dealloc comes after every command buffer that used it is gone (each keeps what it uses
 * until its own -dealloc, alioth_keep_release; this driver's command buffers retain their references even when asked
 * not to), so the work that used the memory was handed to the GPU before any work that takes it again -- and all of this
 * process's GPU work goes through the library's one Gallium context, which runs it in order. Only textures that are
 * nothing but their memory go back: no attachment views, not over an IOSurface, a no-copy buffer or a heap, no
 * swizzle (a lazy one never has one). Memory not taken again within ALIOTH_MLPOOL_IDLE_MS is let go of, as is everything
 * at the system's memory-pressure warning. Off by default because it is new and has not run on the phone.
 */
struct alioth_mlpool_slot {
	struct rwa_device *device;
	struct rwa_texture *texture;
	struct rwa_texture_shape shape;
	BOOL tile_only;
	uint64_t bytes, since;          /* (alioth_shape_bytes; mach time given back) */
};
static struct alioth_mlpool_slot alioth_mlpool[ALIOTH_MLPOOL_SLOTS];
static unsigned alioth_mlpool_n;
static uint64_t alioth_mlpool_held;
static uint64_t alioth_mlpool_idle_ticks;
static int alioth_mlpool_timer;         /* 1 while a trim of idle memory is scheduled */
static os_unfair_lock alioth_mlpool_lock = OS_UNFAIR_LOCK_INIT;

static void alioth_mlpool_trim(BOOL all, const char *why);

static BOOL
alioth_mlpool_on(void)
{
	static dispatch_once_t once;
	static BOOL on;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;
		const char *at;
		mach_timebase_info_data_t tb;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0 ||
		    (at = strstr(args, "metal_memoryless_pool=1")) == NULL || (at != args && at[-1] != ' ')) {
			return;
		}
		mach_timebase_info(&tb);
		alioth_mlpool_idle_ticks = ALIOTH_MLPOOL_IDLE_MS * 1000000ull * tb.denom / tb.numer;
		/* the system's memory pressure: everything kept let go of (the source lives as long as the process) */
		dispatch_source_t pressure = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
		    DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));

		if (pressure != NULL) {
			dispatch_source_set_event_handler(pressure, ^{
				alioth_mlpool_trim(YES, "memory pressure");
			});
			dispatch_resume(pressure);
		}
		on = YES;
		rw_print("metal_memoryless_pool=1: a memoryless texture's memory is kept when it goes and given to the next one "
		    "of its shape (up to %u, %llu MB, %llu ms unused)\n", ALIOTH_MLPOOL_SLOTS, ALIOTH_MLPOOL_BYTES >> 20,
		    ALIOTH_MLPOOL_IDLE_MS);
	});
	return on;
}

static BOOL
alioth_shape_same(const struct rwa_texture_shape *a, const struct rwa_texture_shape *b)
{
	return a->pixel_format == b->pixel_format && a->type == b->type && a->width == b->width && a->height == b->height &&
	    a->depth == b->depth && a->array_length == b->array_length && a->mip_levels == b->mip_levels &&
	    a->sample_count == b->sample_count && a->usage == b->usage;
}

/* slot i out of the pool, the lock held: its texture into gone[*n] */
static void
alioth_mlpool_remove_locked(unsigned i, struct rwa_texture **gone, unsigned *n)
{
	if (gone != NULL) {
		gone[(*n)++] = alioth_mlpool[i].texture;
	}
	alioth_mlpool_held -= alioth_mlpool[i].bytes;
	memmove(&alioth_mlpool[i], &alioth_mlpool[i + 1], (alioth_mlpool_n - i - 1) * sizeof(alioth_mlpool[0]));
	alioth_mlpool_n--;
}

/* the slots unused for ALIOTH_MLPOOL_IDLE_MS (every slot: all) out of the pool, the lock held */
static void
alioth_mlpool_expire_locked(uint64_t now, BOOL all, struct rwa_texture **gone, unsigned *n)
{
	for (unsigned i = alioth_mlpool_n; i-- > 0;) {
		if (all || now - alioth_mlpool[i].since >= alioth_mlpool_idle_ticks) {
			alioth_mlpool_remove_locked(i, gone, n);
		}
	}
}

/* textures taken out of the pool let go of: outside its lock (the library takes its own) */
static void
alioth_mlpool_free(struct rwa_texture **gone, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		mesa.texture_destroy(gone[i]);
	}
	if (n != 0) {
		__atomic_fetch_add(&alioth_mlpool_counts[3], n, __ATOMIC_RELAXED);
	}
}

/* what the pool holds now: how many, and their bytes */
static unsigned
alioth_mlpool_held_now(uint64_t *bytes)
{
	unsigned n;

	os_unfair_lock_lock(&alioth_mlpool_lock);
	n = alioth_mlpool_n;
	*bytes = alioth_mlpool_held;
	os_unfair_lock_unlock(&alioth_mlpool_lock);
	return n;
}

/* a trim of idle memory in ALIOTH_MLPOOL_IDLE_MS, unless one is scheduled already */
static void
alioth_mlpool_schedule(void)
{
	int idle = 0;

	if (__atomic_compare_exchange_n(&alioth_mlpool_timer, &idle, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)ALIOTH_MLPOOL_IDLE_MS * (int64_t)NSEC_PER_MSEC),
		    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			alioth_mlpool_trim(NO, "idle");
		});
	}
}

/* idle memory let go of (all: everything, the memory-pressure handler's); the scheduled trim schedules the next while
 * anything is kept -- the flag cleared before the pool is looked at again, so that memory given back meanwhile is
 * either seen here or schedules its own */
static void
alioth_mlpool_trim(BOOL all, const char *why)
{
	struct rwa_texture *gone[ALIOTH_MLPOOL_SLOTS];
	unsigned n = 0, left;

	os_unfair_lock_lock(&alioth_mlpool_lock);
	alioth_mlpool_expire_locked(mach_absolute_time(), all, gone, &n);
	os_unfair_lock_unlock(&alioth_mlpool_lock);
	alioth_mlpool_free(gone, n);
	if (n != 0 && all) {
		rw_print("metal_memoryless_pool=1: %s: the memory of %u memoryless textures let go of\n", why, n);
	}
	if (!all) {
		__atomic_store_n(&alioth_mlpool_timer, 0, __ATOMIC_RELEASE);
		os_unfair_lock_lock(&alioth_mlpool_lock);
		left = alioth_mlpool_n;
		os_unfair_lock_unlock(&alioth_mlpool_lock);
		if (left != 0) {
			alioth_mlpool_schedule();
		}
	}
}

/* the memory of a memoryless texture of this device, shape and kind that went, or NULL (make new) */
static struct rwa_texture *
alioth_mlpool_take(struct rwa_device *device, const struct rwa_texture_shape *shape, BOOL tile_only)
{
	struct rwa_texture *gone[ALIOTH_MLPOOL_SLOTS], *t = NULL;
	uint64_t now = mach_absolute_time(), bytes = 0;
	unsigned n = 0;

	os_unfair_lock_lock(&alioth_mlpool_lock);
	alioth_mlpool_expire_locked(now, NO, gone, &n);
	for (unsigned i = alioth_mlpool_n; i-- > 0;) {        /* (the newest first) */
		struct alioth_mlpool_slot *s = &alioth_mlpool[i];

		if (s->device == device && s->tile_only == tile_only && alioth_shape_same(&s->shape, shape)) {
			t = s->texture;
			bytes = s->bytes;
			alioth_mlpool_remove_locked(i, NULL, NULL);
			break;
		}
	}
	os_unfair_lock_unlock(&alioth_mlpool_lock);
	alioth_mlpool_free(gone, n);
	if (t != NULL) {
		char why[256] = { 0 };

		/* (what it held is nobody's: not restored into the tiles by the next pass that draws on it) */
		if (mesa.texture_discard != NULL) {
			(void)mesa.texture_discard(device, t, why, sizeof(why));
		}
		__atomic_fetch_add(&alioth_mlpool_counts[0], 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&alioth_mlpool_counts[1], bytes, __ATOMIC_RELAXED);
		__atomic_fetch_add(&alioth_mlpool_totals[0], 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&alioth_mlpool_totals[1], bytes, __ATOMIC_RELAXED);
		RW_ONCE("metal_memoryless_pool=1: a memoryless texture (MTLPixelFormat %u, %ux%u, %u samples) given the memory "
		    "of one of its shape that went, not new memory\n", shape->pixel_format, shape->width, shape->height,
		    shape->sample_count);
	}
	return t;
}

/* a memoryless texture's memory kept for the next one of its shape: YES, or NO (the caller lets it go) */
static BOOL
alioth_mlpool_put(struct rwa_device *device, struct rwa_texture *texture, const struct rwa_texture_shape *shape,
		  BOOL tile_only)
{
	struct rwa_texture *gone[ALIOTH_MLPOOL_SLOTS];
	uint64_t now = mach_absolute_time(), bytes = alioth_shape_bytes(shape);
	unsigned n = 0;

	if (device == NULL || texture == NULL || bytes > ALIOTH_MLPOOL_BYTES) {
		return NO;
	}
	os_unfair_lock_lock(&alioth_mlpool_lock);
	alioth_mlpool_expire_locked(now, NO, gone, &n);
	/* room for it: the oldest let go of first */
	while (alioth_mlpool_n > 0 && (alioth_mlpool_n == ALIOTH_MLPOOL_SLOTS || alioth_mlpool_held + bytes > ALIOTH_MLPOOL_BYTES)) {
		alioth_mlpool_remove_locked(0, gone, &n);
	}
	alioth_mlpool[alioth_mlpool_n++] = (struct alioth_mlpool_slot){ .device = device, .texture = texture,
		.shape = *shape, .tile_only = tile_only, .bytes = bytes, .since = now };
	alioth_mlpool_held += bytes;
	os_unfair_lock_unlock(&alioth_mlpool_lock);
	alioth_mlpool_free(gone, n);
	__atomic_fetch_add(&alioth_mlpool_counts[2], 1, __ATOMIC_RELAXED);
	alioth_mlpool_schedule();       /* (its trim, if none is scheduled) */
	return YES;
}

/* a device that goes: the memory kept of its textures let go of first, while the device is there to take it */
static void
alioth_mlpool_forget(struct rwa_device *device)
{
	struct rwa_texture *gone[ALIOTH_MLPOOL_SLOTS];
	unsigned n = 0;

	os_unfair_lock_lock(&alioth_mlpool_lock);
	for (unsigned i = alioth_mlpool_n; i-- > 0;) {
		if (alioth_mlpool[i].device == device) {
			alioth_mlpool_remove_locked(i, gone, &n);
		}
	}
	os_unfair_lock_unlock(&alioth_mlpool_lock);
	alioth_mlpool_free(gone, n);
}

/*
 * A BLEND LINE, deduplicated the way a repeated refusal is -- but on the CONTENT and not on
 * the call site, which is the difference between this and RW_AGAIN above.
 *
 * These lines are the measurement this driver exists to make, and they repeat enormously:
 * the window server built 127 pipelines in logs/080121-run.log and printed 240 attachment
 * lines, and there were THIRTEEN DISTINCT ONES among them. One boot of Resident Evil 4
 * would be a different order of magnitude -- 7 879 modules in its library -- and the
 * loader keeps the first 256 KB of a log and the last megabyte and drops the middle, which
 * is how 862 identical drawable refusals once pushed out the lines saying whether the game
 * had launched at all.
 *
 * So a line is printed the first time its exact content is seen and then on powers of two
 * of that content's own count, carrying the count. RW_AGAIN cannot do this: its counter is
 * per call site, so it would have suppressed twelve of those thirteen as if they were
 * repetitions of the first.
 *
 * Returns whether it printed, so the caller can attach the pipeline's LABEL to a line that
 * is new -- the label is what names the blend mode, and one per distinct configuration is
 * the whole of what it has to say.
 *
 * 32 entries is more than twice the thirteen a whole boot of the compositor produced, and
 * past it every further distinct line shares one counter rather than being dropped: a table
 * that silently stopped reporting would be the same instrument failure as the flood.
 */
static bool
rw_blend_line(unsigned attachment, unsigned format, const struct rwa_color_blend *b)
{
	static struct {
		unsigned attachment, format;
		struct rwa_color_blend b;
		unsigned long times;
	} seen[32];
	static unsigned nseen;
	static unsigned long beyond;
	unsigned long *times = NULL;

	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].attachment == attachment && seen[i].format == format &&
		    memcmp(&seen[i].b, b, sizeof(*b)) == 0) {
			times = &seen[i].times;
			break;
		}
	}
	if (times == NULL && nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].attachment = attachment;
		seen[nseen].format = format;
		seen[nseen].b = *b;
		times = &seen[nseen].times;
		nseen++;
	}
	if (times == NULL) {
		times = &beyond;
	}
	if ((++*times & (*times - 1)) != 0) {
		return false;
	}
	rw_print("blend: attachment %u format %u blend %u rgb %u/%u op %u alpha %u/%u op %u "
	         "writeMask 0x%x\n", attachment, format, b->blending_enabled,
	         b->source_rgb_blend_factor, b->destination_rgb_blend_factor,
	         b->rgb_blend_operation, b->source_alpha_blend_factor,
	         b->destination_alpha_blend_factor, b->alpha_blend_operation, b->write_mask);
	if (*times > 1) {
		rw_print("  ... and that is the %lu'th pipeline asking for exactly that%s\n",
		         *times, times == &beyond ? ", counting every configuration past the "
		                                    "thirty-two this keeps apart" : "");
	}
	return true;
}

/* The same, for what the LIBRARY made of it: four distinct lines in that whole boot. */
static void
rw_blend_result(unsigned enabled_mask, unsigned write_masks)
{
	static struct { unsigned enabled, masks; unsigned long times; } seen[16];
	static unsigned nseen;
	static unsigned long beyond;
	unsigned long *times = NULL;

	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].enabled == enabled_mask && seen[i].masks == write_masks) {
			times = &seen[i].times;
			break;
		}
	}
	if (times == NULL && nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].enabled = enabled_mask;
		seen[nseen].masks = write_masks;
		times = &seen[nseen].times;
		nseen++;
	}
	if (times == NULL) {
		times = &beyond;
	}
	if ((++*times & (*times - 1)) != 0) {
		return;
	}
	rw_print("blend: the library blends attachments 0x%x and writes 0x%08x (four Gallium "
	         "bits per attachment, R 0x1 .. A 0x8)\n", enabled_mask, write_masks);
	if (*times > 1) {
		rw_print("  ... and that is the %lu'th pipeline it made that of\n", *times);
	}
}

/* The private base class. Only what is used of it is declared, and nothing of its layout.
 * -init is its own (its method list has it); -initWithAcceleratorPort: is abstract there,
 * which is precisely the invitation this file accepts. */
@interface _MTLDevice : NSObject
- (instancetype)init;
/* (2026-12-07, R-9) MTLDeviceSPI getters _MTLDevice answers from its limits table and feature queries (0x181a30d3c,
 * 0x181aaba10, 0x181aa89c4), sent to super where ca_metal=1 does not answer them itself */
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes;
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes;
- (BOOL)supportsRasterOrderGroups;
/* (2026-12-10, W10 P7.1) the getters metal_honest_caps=1 answers and otherwise sends to super: each one is in iOS 16.5's
 * _MTLDevice (Metal.framework's symbols, 0x181a1bda8 .. 0x181aacff0), most of them forwarding to its
 * _MTLDeviceFeatureQueries (+0x160) */
- (BOOL)supportsFamily:(MTLGPUFamily)family;
- (BOOL)supportsFeatureSet:(MTLFeatureSet)set;
- (BOOL)supportsTessellation;
- (BOOL)supportsIndirectTessellation;
- (BOOL)supportsImageBlocks;
- (BOOL)supportsImageBlockSampleCoverageControl;
- (BOOL)areRasterOrderGroupsSupported;
- (BOOL)supportsFunctionPointers;
- (BOOL)supportsFunctionPointersFromRender;
- (BOOL)supportsFunctionPointersFromMesh;
- (BOOL)supportsDynamicLibraries;
- (BOOL)supportsRenderDynamicLibraries;
- (BOOL)supportsRaytracing;
- (BOOL)supportsRaytracingFromRender;
- (BOOL)supportsPrimitiveMotionBlur;
- (BOOL)supportsShaderBarycentricCoordinates;
- (BOOL)areBarycentricCoordsSupported;
- (BOOL)supportsBCTextureCompression;
- (NSUInteger)maxViewportCount;
- (NSUInteger)sparseTileSizeInBytes;
- (NSArray *)counterSets;
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)point;
@end

/* The private bases this driver stands on. Only what is used of each is declared, and
 * nothing of any layout. The designated initialisers are the ones Apple's own driver sends
 * to super (read out of IOGPUMetalCommandQueue 0x1ec16da90, IOGPUMetalCommandEncoder
 * 0x1ec171d14 and AGXA11FamilyComputePipeline 0x2092477e0), which is a better authority
 * than a guess at what an init of this kind ought to be called. */
@interface _MTLObjectWithLabel : NSObject
- (instancetype)init;
@end

@interface _MTLResource : _MTLObjectWithLabel
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id)device descriptor:(id)descriptor;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id)queue
	   retainedReferences:(BOOL)retained
	 synchronousDebugMode:(BOOL)synchronous;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id)commandBuffer;
/* Declared because it is CALLED: that initialiser retains the command buffer and this is the
 * only thing that gives it back (see -[AliothMetalRenderEncoder endEncoding]). */
- (void)endEncoding;
@end

@interface _MTLComputePipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

@interface _MTLRenderPipelineState : NSObject
- (instancetype)initWithDevice:(id)device pipelineStateDescriptor:(id)descriptor;
@end

/*
 * The depth/stencil state's base class, and it is one of the good ones: everything but four
 * methods is Apple's and works for us. Read out of the cache the way the rest of this driver
 * was (tools/metal/absmeth.py over `_MTLDepthStencilState`, 10 selectors):
 *
 *   - -initWithDevice:depthStencilDescriptor: (0x181a29b38) is REAL and is the designated
 *     initialiser. It validates the descriptor field by field -- depthCompareFunction and
 *     each face's stencilCompareFunction, stencilFailureOperation, depthFailureOperation and
 *     depthStencilPassOperation are each compared against 8 and reported through
 *     MTLReportFailure when out of range -- then sends `init` to super
 *     (objc_msgSendSuper2), retains the device into _device and copies the descriptor's
 *     label into _label. It also asserts isKindOfClass: on both arguments (_MTLDevice for
 *     the device, MTLDepthStencilDescriptorInternal for the descriptor) and REPORTS rather
 *     than refuses: the failure paths branch back into the chain and the object is built
 *     either way.
 *   - -device and -label are ivar reads, so they work once that initialiser has run;
 *     -description, -formattedDescription: and -dealloc are Apple's.
 *   - -readsDepth, -writesDepth, -readsStencil, -writesStencil (0x181b1b5e0 and its three
 *     neighbours) are two-instruction NIL-STUBS: they answer NO. Those four are the whole of
 *     <MTLDepthStencilStateSPI> beyond the public protocol, and for a state that does write
 *     depth, NO is a false statement about this object -- so they are the four this driver
 *     overrides, out of the descriptor it was given.
 */
@interface _MTLDepthStencilState : NSObject
- (instancetype)initWithDevice:(id)device depthStencilDescriptor:(id)descriptor;
@end

/* The sampler has a real base class that owes its protocol nothing, and the initialiser
 * AGXA11FamilySampler sends to super (0x20930f0f0 -> 0x181a2d414). */
@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id)device samplerDescriptor:(id)descriptor;
@end

/*
 * The one struct Metal reads out of a device by raw pointer, and the one answer on this
 * device that cannot be a refusal. Nothing here is guessed: the name and all three field
 * types are Apple's own, out of the type encoding MTLDeviceSPI records for the method
 * (`tools/metal/protometh.py`, joined to `absmeth.py` by implementation address):
 *
 *     -targetDeviceInfo    r^{MTLTargetDeviceArch=QI*}16@0:8
 *
 * so this declaration makes our method's recorded encoding the same string as Apple's,
 * rather than a `^v` that happens to pass in the same register. Which field means what was
 * read separately, off the readers -- see -targetDeviceInfo.
 */
struct MTLTargetDeviceArch {
	uint64_t target;      /* +0x00: nothing on this path reads it; Apple's own branch writes 0 */
	uint32_t version;     /* +0x08: the second half of MTLCompilerCache::Version{1, version} */
	char *name;           /* +0x10: formatted into "<pipelinelib>/pipelines.%s", never nil */
};

/* The offsets are the point of the struct, so they are checked rather than trusted: 0x10 is
 * the offset in the instruction that crashed without this answer. */
_Static_assert(sizeof(struct MTLTargetDeviceArch) == 24 &&
	       __builtin_offsetof(struct MTLTargetDeviceArch, version) == 0x8 &&
	       __builtin_offsetof(struct MTLTargetDeviceArch, name) == 0x10,
	       "Metal reads the name at +0x10 (0x181a3ca3c) and the version at +0x8");

@interface AliothMetalDevice : _MTLDevice {
	io_service_t _acceleratorService;   /* the IOAcceleratorES service Metal handed us */
	io_connect_t _gpu;                  /* this port's own gpu client, or IO_OBJECT_NULL */
	struct rwa_device *_mesa;           /* Mesa's screen and context, or NULL */
	BOOL _assertions;                   /* Metal's own assertion switch, stored for it */
	struct MTLTargetDeviceArch _target;     /* answered by pointer; see -targetDeviceInfo */
	char _targetName[96];               /* the bytes _target.name points at, inside the object */
	NSMutableDictionary *_tileProxies;  /* (the K40's, 11-16) -aliothTileProxyLike:'s, by "format WxH" */
}
/* Not part of any Metal protocol: how this driver's own objects reach the compiler. */
- (struct rwa_device *)mesaDevice;
/* (the K40's, 11-16) a one-sample texture of the driver's own like `texture` (format, size) for a multisample pass to
 * resolve into in the tiles before a blit copies it into `texture` (an IOSurface's: alioth_tile_resolve_fits); one
 * per format and size, kept for the device's life, never evicted (a pass may hold it); nil past 8 of them */
- (id)aliothTileProxyLike:(id)texture;
/* and the argument encoder of one function's `[[buffer(n)]]` set, which the method this
 * driver installs into Metal's own _MTLFunction forwards to (the end of this file says
 * why it has to): the layout is read out of the function's own bitcode, which is the one
 * thing Metal has here and its reflection has not. */
- (id)aliothArgumentEncoderForFunction:(id)function bufferIndex:(NSUInteger)index;
@end

/* Declaring the protocol is the gate both assertions in MTLAddDevice read. Done at +load
 * for the bundle case (Metal loads us, so Metal is already there) and again before the
 * first use, because a library can also be brought in by hand, before Metal. */
static void
ensure_spi(Class cls)
{
	Protocol *spi = objc_getProtocol("MTLDeviceSPI");

	if (spi == NULL) {
		rw_print("MTLDeviceSPI is not in this process yet; "
		         "MTLAddDevice would abort\n");
		return;
	}
	if (!class_conformsToProtocol(cls, spi) && !class_addProtocol(cls, spi)) {
		rw_print("class_addProtocol(MTLDeviceSPI) refused\n");
	}
	/* and the one method of Metal's OWN function class this driver has to answer: it is
	 * installed here for the same reason the protocol is declared here, and the whole of
	 * why it is installed at all is at the end of this file. */
	ensure_function_encoder();
}

/* One request of this port's own gpu client, shaped like the msm ioctl it stands for
 * (iokit/Kernel/HakiosGPU.cpp: kMsmGetParam = 0x40, struct msm_param). The parameters
 * worth asking for are 0x03 CHIP_ID (with the speed bin in the high half), 0x02 GMEM_SIZE
 * and 0x04 MAX_FREQ. Mesa reaches the same client the same way. */
static bool
gpu_param(io_connect_t gpu, uint32_t which, uint64_t *value)
{
	struct {
		uint32_t pipe, param;
		uint64_t value;
		uint32_t len, pad;
	} request = { .pipe = 0, .param = which, .value = 0, .len = 0, .pad = 0 };
	size_t size = sizeof(request);

	if (gpu == IO_OBJECT_NULL) {
		return false;
	}
	if (IOConnectCallStructMethod(gpu, 0x40, &request, sizeof(request), &request,
				      &size) != KERN_SUCCESS) {
		return false;
	}
	*value = request.value;
	return true;
}

/* The kernel's gpu interface, by the numbers its own header gives
 * (iokit/Kernel/HakiosGPU.cpp). */
enum {
	kDrmGemClose  = 0x09,
	kMsmGetParam  = 0x40,
	kMsmGemNew    = 0x42,
	kMsmGemInfo   = 0x43,
};
#define MSM_INFO_GET_IOVA  1

struct gem_new   { uint64_t size; uint32_t flags, handle; };
struct gem_info  { uint32_t handle, info; uint64_t value; uint32_t len, pad; };
struct gem_close { uint32_t handle, pad; };

#define RW_MAX_BUFFERS 32

@class AliothMetalCommandQueue;
@class AliothMetalWork;

@interface AliothMetalComputePipeline : _MTLComputePipelineState {
	AliothMetalDevice *_owner;
	struct rwa_compute *_compute;
	struct rwa_compute_info _info;
	/* (12-09, W9 A3.2: metal_nocopy=1) the [[buffer(n)]] and [[texture(n)]] slots the kernel stores to, bit n, worked
	 * out from its reflection at the first ask (-aliothWrittenSlots:textures:) */
	uint64_t _written[2];
	int _writtenKnown;
	struct alioth_trace_pipe *_trace;       /* (2026-12-23, metal_draw_trace=N) its kernel's name; NULL: off */
}
/* (2026-12-23, metal_draw_trace=N) what a dispatch's line says of it, kept (and freed) by it; NULL when not kept */
- (void)aliothTraceKeep:(struct alioth_trace_pipe *)trace;
- (const struct alioth_trace_pipe *)aliothTrace;
@end

/* One recorded dispatch. Metal's rule is that nothing runs until the command buffer is
 * committed, so an encoder records and the command buffer runs; dispatching at encode time
 * would be less code and would quietly reorder work. */
@interface AliothMetalComputePipeline (AliothMetalInternal)
- (instancetype)initWithAliothDevice:(AliothMetalDevice *)device
			     compute:(struct rwa_compute *)compute
				info:(const struct rwa_compute_info *)info
			  descriptor:(id)descriptor;
- (struct rwa_compute *)compute;
/* (the K40's) Metal's pipeline reflection of it, autoreleased; nil when the library has none */
- (id)aliothReflection;
/* (12-09, metal_nocopy=1) the buffer (or texture) slots it may write, one bit each; every bit without reflection */
- (uint64_t)aliothWrittenSlots:(unsigned)stage textures:(BOOL)textures;
@end

@class AliothMetalCommandBuffer;

@interface AliothMetalCommandQueue : _MTLCommandQueue
- (instancetype)initWithAliothDevice:(AliothMetalDevice *)device descriptor:(id)descriptor;
- (dispatch_queue_t)aliothWaitQueue;    /* (the K40's) where its buffers wait for the GPU, in order */
/* (the K40's) on the wait queue only: when its last buffer was seen finished, for the next one's GPUStartTime */
@property (nonatomic) uint64_t aliothLastGPUEnd;
/* (the K40's) its buffers run in enqueue order: a place taken at -enqueue, the run at -commit once it is first */
- (void)aliothEnqueue:(AliothMetalCommandBuffer *)buffer;
- (void)aliothCommitInOrder:(AliothMetalCommandBuffer *)buffer;
/* (2026-12-10, W11 A1, metal_wait_batch=1) a flushed buffer's wait for the GPU, batched with the others' */
- (void)aliothAwait:(void *)fence device:(struct rwa_device *)device cut:(BOOL)cut
	       then:(void (^)(int waited, const char *why, uint64_t end))complete;
@end

@interface AliothMetalCommandBuffer : _MTLCommandBuffer
- (instancetype)initWithAliothQueue:(AliothMetalCommandQueue *)queue;
- (void)recordWork:(AliothMetalWork *)work;
- (void)recordBlit:(id)blit;
- (id)device;
- (BOOL)aliothCommitted;
- (void)aliothRun;
/* (the K40's, 11-16) -setBytes: and its kin: the bytes copied into this buffer's upload area, which is kept until the
 * command buffer goes; the buffer and the offset they landed at (256-byte aligned), or nil */
- (id)aliothUpload:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset;
/* (the K40's, 11-16) the number of the next render pass made on it, for its visibility results */
- (unsigned)aliothNextPass;
/* (12-10, W10 P4.3) metal_nocopy=1: a resource an encoder of it names with -useResource:usage: (AliothMirror) */
- (void)aliothMirrorUse:(id)resource usage:(NSUInteger)usage;
@end

@interface AliothMetalComputeEncoder : _MTLCommandEncoder
- (instancetype)initWithAliothCommandBuffer:(AliothMetalCommandBuffer *)commandBuffer;
@end

/*
 * (the K40's) The blit encoder. It answered nil, and SpriteKit, SceneKit and most engines upload their textures with
 * one (a staging buffer copied into the texture) and make their mipmaps with one. Each copy, fill and mipmap chain is
 * recorded in the command buffer's order and done by the processor at -commit, after the GPU has finished whatever
 * came before it in that buffer (mesa.finish): every buffer of ours is memory the processor maps, and every texture is
 * read and written through the compiler library's texture_read / texture_write, which know its layout. Slower than the
 * GPU's own copy engine, and right; the GPU path can come later behind the same records.
 */
enum {
	ALIOTH_BLIT_FILL, ALIOTH_BLIT_BUFFER_TO_BUFFER, ALIOTH_BLIT_BUFFER_TO_TEXTURE, ALIOTH_BLIT_TEXTURE_TO_BUFFER,
	ALIOTH_BLIT_TEXTURE_TO_TEXTURE, ALIOTH_BLIT_MIPMAPS,
	ALIOTH_BLIT_RESOLVE,    /* a render pass's MultisampleResolve, recorded at its end; the GPU does this one */
};

@interface AliothMetalBlit : NSObject {
@public
	int kind;
	id source, destination;         /* retained */
	NSUInteger sourceOffset, destinationOffset, length;
	uint8_t value;
	NSUInteger sourceBytesPerRow, sourceBytesPerImage, destinationBytesPerRow, destinationBytesPerImage;
	NSUInteger sourceSlice, sourceLevel, destinationSlice, destinationLevel;
	MTLOrigin sourceOrigin, destinationOrigin;
	MTLSize size;
	NSUInteger options;             /* (2026-12-23) a buffer/texture copy's MTLBlitOption: metal_ds_blit=1's */
}
@end

@interface AliothMetalBlitEncoder : _MTLCommandEncoder
- (instancetype)initWithAliothCommandBuffer:(AliothMetalCommandBuffer *)commandBuffer;
@end

/*
 * (the K40's) Fences and events. The GPU has one ring and a command buffer's work runs in order at -commit, so a fence
 * orders nothing that is not in order already -- but the OBJECT has to exist: -newFence answered nil, and an engine
 * that makes its fences up front asserts on that. An event (MTLEvent, and MTLSharedEvent: the same object here) has a
 * value: -encodeSignalEvent:value: is recorded in the command buffer's order, and at -commit, once the GPU has finished
 * what came before it, the value is set and the listeners waiting for it are told. A wait is recorded too and checked
 * there; it cannot hold the work back for a value the processor sets later (the work runs on the committing thread),
 * and says so once.
 */
@interface AliothMetalFence : NSObject {
@public
	id device;                      /* not retained: the device outlives what it makes */
	NSString *label;
}
@end

@interface AliothMetalEvent : NSObject {
@public
	id device;
	NSString *label;
	uint64_t value;                 /* under @synchronized (self) */
	NSMutableArray *waiting;        /* @[ listener, value, block ] each */
}
- (void)aliothSignal:(uint64_t)value;
@end

@interface AliothMetalSignal : NSObject {
@public
	AliothMetalEvent *event;        /* retained */
	uint64_t value;
	BOOL wait;                      /* -encodeWaitForEvent:value:, not a signal */
}
@end

/*
 * (the K40's, 11-16) VISIBILITY RESULTS. -setVisibilityResultMode:offset: did nothing, and the visibilityResultBuffer
 * was never written: an engine culling with occlusion queries read whatever was there (zero: "hidden"). Now each mode
 * change is a step in the command buffer's order; at -commit a step ends the occlusion query of the step before it in
 * the pass and begins its own (rwa_query_*: Gallium's occlusion counter, or its predicate for Boolean). Before
 * the next encoder runs, -aliothQueriesBack sums the pass's samples at each offset and writes them there
 * as one 64-bit value (Boolean: 1 or 0) -- a later pass's value for an offset over an earlier one's, an offset never
 * enabled left alone. Draws another thread makes meanwhile count too (one context); a parallel pass's sub-encoders
 * count as passes of their own.
 */
@interface AliothMetalQuery : NSObject {
@public
	NSUInteger mode, offset;        /* MTLVisibilityResultMode: 0 off, 1 Boolean, 2 Counting */
	id buffer;                      /* retained: the pass's visibilityResultBuffer */
	BOOL endPass;                   /* the last step, including a pass already disabled */
	unsigned pass;                  /* which render pass of the command buffer (-aliothNextPass) */
	struct rwa_query *query;        /* begun at -commit for this step, until the next step of the pass */
}
@end

/* (2026-12-10, W10 P7.1) metal_strict=1: a feature an encoder refused (alioth_refused), recorded where the call was
 * made; -aliothRun fails the command buffer there with this sentence (Metal's error status) */
@interface AliothMetalRefusal : NSObject {
@public
	char why[400];
}
@end

@implementation AliothMetalRefusal
@end

/* the refusal recorded into an encoder's recorder (anything answering -recordBlit:, as a visibility step is) */
static void
alioth_refusal_record(id recorder, unsigned feature, id receiver, SEL call)
{
	AliothMetalRefusal *r = [[AliothMetalRefusal alloc] init];

	snprintf(r->why, sizeof(r->why), "metal_strict=1: -[%s %s] asked for %s, which this driver does not implement",
	    receiver != nil ? object_getClassName(receiver) : "?", call != NULL ? sel_getName(call) : "?",
	    alioth_refused_name[feature]);
	[recorder recordBlit:r];
	[r release];
}

/*
 * (2026-12-10, W10 P7.1) A pipeline descriptor that LINKS FUNCTIONS -- MTLLinkedFunctions (linkedFunctions on a compute
 * descriptor, vertexLinkedFunctions / fragmentLinkedFunctions on a render one: functions, binaryFunctions,
 * privateFunctions) or preloadedLibraries -- for function pointers, visible function tables or dynamic libraries. No AIR
 * this frontend translates calls through one, and until now the fields went unread: the pipeline was built without
 * them. Counted and said (alioth_refused); YES only with metal_strict=1, and then the pipeline is refused.
 */
static BOOL
alioth_linked_functions(id device, SEL call, id descriptor)
{
	static const char *const holders[] = { "linkedFunctions", "vertexLinkedFunctions", "fragmentLinkedFunctions" };
	static const char *const lists[] = { "functions", "binaryFunctions", "privateFunctions" };
	BOOL any = NO;

	for (unsigned i = 0; i < 3 && !any && descriptor != nil; i++) {
		SEL get = sel_getUid(holders[i]);

		if (![descriptor respondsToSelector:get]) {
			continue;
		}
		id linked = ((id (*)(id, SEL))objc_msgSend)(descriptor, get);

		for (unsigned j = 0; j < 3 && !any && linked != nil; j++) {
			SEL list = sel_getUid(lists[j]);

			if ([linked respondsToSelector:list]) {
				id functions = ((id (*)(id, SEL))objc_msgSend)(linked, list);

				any = [functions respondsToSelector:@selector(count)] && [functions count] != 0;
			}
		}
	}
	if (!any && descriptor != nil && [descriptor respondsToSelector:sel_getUid("preloadedLibraries")]) {
		id libraries = ((id (*)(id, SEL))objc_msgSend)(descriptor, sel_getUid("preloadedLibraries"));

		any = [libraries respondsToSelector:@selector(count)] && [libraries count] != 0;
	}
	return any && alioth_refused(RF_FUNCTION_POINTERS, device, call, "a pipeline descriptor links functions or "
	    "libraries that no translated shader can call; the pipeline is built without them");
}

/*
 * (the K40's) MTLHeap. Metal's heap is one allocation its resources are cut out of; this one gives each resource an
 * allocation of its own through the device, which is the same thing to everything but the bookkeeping -- and an engine
 * that sizes its heaps (-heapBufferSizeAndAlignWithLength:options:) and allocates from them gets an object instead of
 * nil. The size is accounted, not enforced: a heap here never refuses for being full, and -usedSize only grows.
 */
@interface AliothMetalHeap : NSObject {
@public
	id device;                      /* not retained: the device outlives what it makes */
	NSString *label;
	NSUInteger size, used, storageMode, cpuCacheMode, hazardTrackingMode, type;
	uint64_t live;                  /* (2026-12-10, W10 P7.1) bytes of its resources still alive (atomic) */
}
/* (W10 P7.1, metal_honest_caps=1) a resource made from it went: its bytes are available again */
- (void)aliothGiveBack:(uint64_t)bytes;
@end

/* One shared attachment for every draw and load action of a render pass, including
 * the sub-encoders of a parallel pass. It is prepared on replay, not at encoding. */
@interface AliothMetalSplitZS : NSObject {
@public
	id depth, stencil, depthResolve, stencilResolve;
	NSUInteger depthResolveFilter, stencilResolveFilter;
	NSUInteger depthStore, stencilStore;
	unsigned load;
	struct rwa_texture *target;
	const char *invalid;
	BOOL prepareFailed;
}
- (struct rwa_texture *)prepare:(char *)why size:(size_t)size;
- (BOOL)finish:(char *)why size:(size_t)size;
@end

/* (the K40's) MTLParallelRenderCommandEncoder (its comment is at its implementation) */
@interface AliothMetalParallelRenderEncoder : NSObject {
	BOOL _lateResolve;      /* a resolve asked for after the sub-encoders were made */
	AliothMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder */
	MTLRenderPassDescriptor *_descriptor;
	AliothMetalSplitZS *_splitZS;
	NSMutableArray *_recorders;
	NSString *_label;
	BOOL _ended;
}
- (instancetype)initWithAliothCommandBuffer:(AliothMetalCommandBuffer *)commandBuffer
				  descriptor:(MTLRenderPassDescriptor *)descriptor;
@end

@interface AliothMetalRenderEncoder : _MTLCommandEncoder
- (instancetype)initWithAliothCommandBuffer:(AliothMetalCommandBuffer *)commandBuffer
				  descriptor:(id)descriptor splitZS:(AliothMetalSplitZS *)splitZS;
/* (the K40's) where this encoder's work goes: its command buffer, or a parallel encoder's recorder for one of its
 * sub-encoders (anything answering -recordWork: and -recordBlit:; not retained: it outlives the encoder) */
- (void)aliothSetRecorder:(id)recorder;
/* Every form of every draw method records through this one, indexed or not: the thirteen
 * lines that copy the encoder's state into the work item are the same either way, and two
 * copies of them are how one form ends up carrying state the other does not. */
- (void)recordDraw:(NSUInteger)primitive
       vertexStart:(NSUInteger)start
	     count:(NSUInteger)count
       indexBuffer:(id)indexBuffer
	 indexType:(NSUInteger)indexType
       indexOffset:(NSUInteger)indexOffset
	baseVertex:(NSInteger)baseVertex
     instanceCount:(NSUInteger)instances
      baseInstance:(NSUInteger)baseInstance;
@end

@interface AliothMetalRenderPipeline : _MTLRenderPipelineState {
	AliothMetalDevice *_owner;
	struct rwa_render *_render;
	struct rwa_render_info _info;
	uint64_t _written[2][2];        /* (12-09, metal_nocopy=1) as the compute pipeline's, [stage][buffers, textures] */
	int _writtenKnown;
	struct alioth_trace_pipe *_trace;       /* (2026-12-23, metal_draw_trace=N) its stages, blend; NULL: off */
}
- (struct rwa_render *)render;
/* (2026-12-23, metal_draw_trace=N) what a draw's line says of it, kept (and freed) by it; NULL when not kept */
- (void)aliothTraceKeep:(struct alioth_trace_pipe *)trace;
- (const struct alioth_trace_pipe *)aliothTrace;
/* (the K40's) Metal's pipeline reflection of it, autoreleased; nil when the library has none */
- (id)aliothReflection;
/* (12-09, metal_nocopy=1) the buffer (or texture) slots of a stage (0 vertex, 1 fragment) it may write, one bit each */
- (uint64_t)aliothWrittenSlots:(unsigned)stage textures:(BOOL)textures;
/* Not part of any Metal protocol: whether this pipeline's fragment shader stores to
 * [[depth]], which only whoever read the shader knows. A pass without a depth attachment
 * drops those writes -- Metal's own behaviour -- and a draw that says so is the difference
 * between a measurement and a colour attachment holding its clear value. */
- (BOOL)writesDepth;
/* Which buffer indices this pipeline's vertex stage FETCHES ATTRIBUTES from, one bit
 * each, and how many slots that covers. Metal has ONE table behind
 * -setVertexBuffer:offset:atIndex: and both the vertex descriptor's layouts and the
 * stage's [[buffer(n)]] arguments read out of it, so the encoder cannot know which an
 * index is until it knows the pipeline -- and this is what the draw splits the table
 * with. Zero for a stage that fetches nothing, which is every pipeline this driver drew
 * before the layout existed. */
- (unsigned)vertexStreamMask;
- (unsigned)vertexStreamCount;
/* And the element array the compiler library built out of the descriptor and the module's
 * own interface: how many, and which Metal [[attribute(n)]] each one is. The order is the
 * shader's driver_location order and not Metal's attribute order (docs/metal.md 10.44), so
 * these two are the only way a caller can read that mapping back instead of trusting it --
 * which is what metal_drv_test --draw-attrib prints beside its pixels. Not part of any
 * Metal protocol; Metal's own pipeline reflection would report the same thing. */
- (unsigned)vertexElementCount;
- (unsigned)vertexElementAttribute:(unsigned)index;
@end

/*
 * (11-19) What a command buffer's works refer to, kept by the command buffer ONCE each instead of by every work:
 * Flutter's 48 draws a buffer name the same pipeline, buffers and textures over and over, and each work retained ~10
 * of them at -recordWork: and released them again when it went (objc_release 3.9% and -[AliothMetalWork dealloc]
 * 2.5% of the Metal run thread in round b114, the retains on the encoding thread besides). A small cache of the
 * objects kept last catches the repeats; a miss keeps an object twice, which is only a second retain. Released when
 * the command buffer goes, with its works -- what they refer to lives until then, as Metal's retained references
 * promise. Works recorded by a parallel encoder's sub-encoders (AliothMetalRecorder) still retain their own.
 */
struct alioth_keep {
	id *items;
	unsigned count, room;
	id cache[64];
};

static void
alioth_keep(struct alioth_keep *k, id object)
{
	if (object == nil) {
		return;
	}
	unsigned h = (unsigned)(((uintptr_t)object >> 4) ^ ((uintptr_t)object >> 11)) & 63;

	if (k->cache[h] == object) {
		return;
	}
	k->cache[h] = object;
	if (k->count == k->room) {
		unsigned room = k->room != 0 ? k->room * 2 : 64;
		id *items = hm_realloc(5495, k->items, room * sizeof(id));

		if (items == NULL) {
			[object retain];        /* (no room to note it: kept for good rather than let go of too early) */
			return;
		}
		k->items = items;
		k->room = room;
	}
	k->items[k->count++] = [object retain];
}

static void
alioth_keep_release(struct alioth_keep *k)
{
	for (unsigned i = 0; i < k->count; i++) {
		[k->items[i] release];
	}
	hm_free(k->items);
	bzero(k, sizeof(*k));
}

@interface AliothMetalWork : NSObject {
@public
	AliothMetalComputePipeline *pipeline;
	AliothMetalRenderPipeline *render;      /* set instead for a draw */
	BOOL clearOnly;                         /* (the K40's) neither: a pass that clears and draws nothing */
	id color[8];
	unsigned colorCount;
	float clearColor[4];
	BOOL clears;
	/* (the K40's, 11-16) each colour attachment's clear colour and which clear (bit i); MTLDepthClipModeClamp */
	float clearColors[8][4];
	unsigned clearMask;
	BOOL depthClamp;
	/* (the K40's, 11-16) ALIOTH_DISCARD: attachments whose contents the pass's store actions let go (-endEncoding) */
	BOOL discard;
	/* (the K40's, 11-16) colour attachments resolved in the tiles (rwa_draw.tile_resolve_mask), at tileSamples */
	unsigned tileMask, tileSamples;
	/* (2026-12-12, S2.1) the pass descriptor's renderTargetWidth / Height (rwa_draw.render_width / render_height) */
	unsigned renderWidth, renderHeight;
	/* the depth/stencil attachment of the pass, its two load actions and the state
	 * bound when the draw was encoded. Separate flags per aspect because Metal keeps
	 * two attachment descriptors over one texture and a pass that clears the depth and
	 * keeps the stencil is ordinary. */
	id depth;
	AliothMetalSplitZS *splitZS;
	id depthStencilState;
	float clearDepth;
	unsigned clearStencil;
	BOOL clearsDepth, clearsStencil;
	unsigned stencilReference[2];
	float depthRange[2];
	BOOL hasDepthRange;
	float viewport[4];                      /* (the K40's) MTLViewport's rectangle, when hasViewport */
	BOOL hasViewport;
	unsigned threadgroupBytes[8];           /* (the K40's) a dispatch's -setThreadgroupMemoryLength: by index (11-18: 8) */
	unsigned cullMode, frontCCW, fillLines; /* (the K40's) the encoder's rasterizer state (rwa_draw says how) */
	unsigned scissor[4];                    /* ... and its MTLScissorRect, when hasScissor */
	BOOL hasScissor;
	float blendColor[4];                    /* (the K40's) -setBlendColorRed:..., zero by default */
	float depthBias[3];                     /* (the K40's) -setDepthBias:slopeScale:clamp:, zeros: none */
	id indirectBuffer;                      /* (the K40's) an indirect draw's arguments, read at -commit */
	NSUInteger indirectOffset;
	unsigned primitive, vertexStart, vertexCount;
	/* the index buffer of an indexed draw and the three numbers that come with it in
	 * the same Metal call; indexBuffer nil is -drawPrimitives:, and then vertexCount
	 * counts vertices rather than indices */
	id indexBuffer;
	unsigned indexType;
	size_t indexBufferOffset;
	int baseVertex;
	unsigned instanceCount, baseInstance;
	id vertexBuffers[RW_MAX_BUFFERS];
	size_t vertexBufferOffsets[RW_MAX_BUFFERS];
	unsigned vertexBufferCount;
	id buffers[RW_MAX_BUFFERS];
	/* Metal's own `offset:` for each of them, which until argument buffers existed was
	 * refused at the encoder as unimplemented. It is RECORDED here and judged at the
	 * draw instead, because which indices may carry one is the pipeline's answer: a
	 * member of an argument buffer has its own offset and a buffer argument still has
	 * none. */
	size_t bufferOffsets[RW_MAX_BUFFERS];
	id textures[RW_MAX_BUFFERS];
	id samplers[RW_MAX_BUFFERS];
	unsigned count, textureCount, samplerCount;
	unsigned groups[3], size[3];
	/* (the K40's, 11-17) a piece of a grid that does not divide into its threadgroups: its first thread
	 * (-dispatchThreads:threadsPerThreadgroup:, rwa_dispatch_base); zero for every other dispatch */
	unsigned gridBase[3];
	/* (the K40's, 11-17) and that grid's threads and threadgroup size, for every piece of it (the base-0 one too):
	 * a kernel that reads the grid's shape gets it from them (rwa_dispatch_grid); zero for every other dispatch */
	unsigned gridThreads[3], gridSize[3];
	/* (the K40's) set by -aliothRetainReferences (the command buffer's -recordWork:); keptIndirect is the indirect
	 * buffer as retained, which outlives indirectBuffer's being cleared once it is read */
	BOOL retainsReferences;
	BOOL keptByBuffer;                      /* (11-19) its references kept by its command buffer (alioth_keep) instead */
	id keptIndirect;
	/* (the K40's) a draw's vertex stage's textures and samplers (rwa_draw.vertex): until 11-09 never bound */
	id vertexTextures[RW_MAX_BUFFERS];
	id vertexSamplers[RW_MAX_BUFFERS];
	unsigned vertexTextureCount, vertexSamplerCount;
}
/* (the K40's) everything this work refers to kept alive until the work is let go of, as Metal keeps what a command
 * buffer references (retainedReferences) */
- (void)aliothRetainReferences;
/* (11-19) ... or kept by the command buffer it is recorded in, once per object (struct alioth_keep) */
- (void)aliothKeepReferencesIn:(struct alioth_keep *)keep;
@end

@interface AliothMetalTexture : _MTLResource {
	AliothMetalDevice *_owner;
	struct rwa_texture *_texture;
	struct rwa_texture_shape _shape;
	BOOL _lazy;                /* (the K40's, 11-16) memoryless: _texture made at the first -mesaTexture */
	BOOL _noTileOnly;          /* (the K40's, 11-17) a pass resolves its depth: its samples are kept in memory */
	BOOL _lazyTileOnly;        /* (2026-12-22) memoryless, and its memory made by texture_create_tile_only (the pool's key) */
	BOOL _imported;            /* (the K40's, 11-16) over an IOSurface the kernel gave the GPU (a drawable's) */
	int _responsibleProcess;   /* as on the buffer: accounting, not behaviour */
	id _parent;                /* (the K40's) a view's texture, retained: -parentTexture */
	NSUInteger _parentLevel, _parentSlice;   /* (the K40's) where a view starts in its parent */
	NSMutableDictionary *_attachmentViews;   /* (the K40's) views of one level and slice passes drew into */
	BOOL _swizzled;                          /* (the K40's) sampling reads _swizzle's channels (rwa_texture_swizzle) */
	MTLTextureSwizzleChannels _swizzle;
	void *_shadowSurface;                    /* (the K40's) the IOSurface this texture stands in for, retained */
	NSUInteger _shadowPlane;
	void *_peekSurface;                      /* (the K40's, 11-16) metal_drawable_peek=1: the IOSurface, retained */
	/* (2026-12-07, R-9 G3) an RGBA8 copy of a 4:2:0 two-plane IOSurface, asked for as MTLPixelFormatYCBCR8_420_2P:
	 * the surface (retained), its seed at the last conversion, its matrix (1 BT.601, 2 BT.709, 3 BT.2020, 4 SMPTE 240M)
	 * and range, and the format -pixelFormat answers (the one asked for) */
	void *_ycbcrSurface;
	uint32_t _ycbcrSeed;
	int _ycbcrMatrix;
	BOOL _ycbcrFull;
	NSUInteger _askedFormat;
	/* (12-09, W9 A3.2) metal_nocopy=1: a texture laid over a caller's memory (a no-copy buffer's at an offset, or the
	 * pages -newTextureWithBytesNoCopy: was given) -- its texel (0, 0) there, the rows' length and a texel's; the buffer,
	 * retained (nil: pages of its own, with their deallocator); the serials of alioth_mirror_* */
	char *_mirrorBytes;
	NSUInteger _mirrorRow, _mirrorTexel, _mirrorOffset, _mirrorLength;
	id _mirrorBuffer;
	void (^_mirrorFree)(void *, NSUInteger);
	uint64_t _mirrorSerial[2];
	uint64_t _accounted;      /* (2026-12-10, W10 P7.1) its bytes (an estimate) in alioth_allocated, given back */
	id _heap;                 /* (W10 P7.1, metal_honest_caps=1) the heap it was made from, retained; nil */
	uint64_t _heapBytes;      /* ... and what the heap counted for it (its own measure), given back */
	/* (2026-12-22, metal_tile_unresolve=1) a multisample texture whose last pass was resolved in the tiles: its
	 * samples were never written, and its newest picture is in this one-sample resolve texture (retained);
	 * nil: in its own samples */
	id _samplesIn;
}
@property (readonly) struct rwa_texture *mesaTexture;
/* (2026-12-22, metal_tile_unresolve=1) where this multisample texture's newest picture is, when not in its samples */
@property (retain, setter=aliothSetSamplesIn:) id aliothSamplesIn;
/* (2026-12-10, W10 P7.1) its memory counted in the device's currentAllocatedSize (an estimate from its shape) */
- (void)aliothAccount;
/* (W10 P7.1, metal_honest_caps=1) made from this heap: -heap answers it, and its bytes go back to it at -dealloc */
- (void)aliothSetHeap:(id)heap bytes:(uint64_t)bytes;
/* (the K40's, 11-16) made with no compiler-library texture yet: memoryless, given memory at the first -mesaTexture */
- (void)aliothSetLazy;
/* (the K40's, 11-17) a pass resolves this memoryless depth/stencil texture: not one that lives only in the tiles */
- (void)aliothNoTileOnly;
/* (the K40's, 11-16) over an IOSurface (a drawable's), or a view of one: never resolved into in the tiles */
- (void)aliothSetImported;
- (BOOL)aliothImported;
/* (the K40's, 11-16) the same with the surface, kept for metal_drawable_peek=1 (-[AliothMetalCommandBuffer aliothPeekBack]) */
- (void)aliothSetImportedSurface:(void *)surface;
- (void *)aliothPeekSurface;
/* (the K40's) what a pass draws into for this texture at an attachment's level and slice */
- (id)aliothAttachmentLevel:(NSUInteger)level slice:(NSUInteger)slice;
/* (the K40's) what sampling it reads, channel by channel: MTLTextureDescriptor.swizzle, a view's */
- (BOOL)aliothSetSwizzle:(MTLTextureSwizzleChannels)swizzle;
/* (the K40's) a SHADOW: this texture stands in for an IOSurface built around memory of the process's own, which the
 * GPU cannot take (the kernel will not describe it) -- filled from the surface now, written back into it after each
 * command buffer that draws or computes into it is done (-[AliothMetalCommandBuffer aliothShadowsBack]) */
- (BOOL)aliothShadowSurface:(void *)surface plane:(NSUInteger)plane;
- (AliothMetalTexture *)aliothShadowRoot;      /* the shadow this texture is, or is a view of; nil for none */
- (void)aliothShadowWriteBack;
/* (2026-12-07, R-9 G3) this RGBA8 texture is the copy of a 4:2:0 IOSurface ('420v'/'420f') CoreAnimation asked for as
 * MTLPixelFormatYCBCR8_420_2P: converted now, and again by -aliothYCbCrUpdate once the surface's seed has moved
 * (-[AliothMetalCommandBuffer aliothYCbCrRefresh], before a buffer that reads it is run). NO: not converted. */
- (BOOL)aliothYCbCrSurface:(void *)surface matrix:(int)matrix full:(BOOL)full;
- (BOOL)aliothYCbCrUpdate;      /* NO: the surface could not be read (the copy keeps what it had) */
- (void)aliothSetAskedFormat:(NSUInteger)format;        /* what -pixelFormat answers from now on (500 over RGBA8) */
/* (12-09, W9 A3.2) metal_nocopy=1: this texture is the GPU's copy of `bytes` (rows of `row` bytes, `texel` bytes a texel)
 * -- of `buffer`'s pages at `offset`, or, with no buffer, of pages of its own handed to `deallocator` when it goes */
- (void)aliothMirrorBytes:(char *)bytes row:(NSUInteger)row texel:(NSUInteger)texel buffer:(id)buffer
		   offset:(NSUInteger)offset length:(NSUInteger)length deallocator:(void (^)(void *, NSUInteger))deallocator;
- (AliothMetalTexture *)aliothMirrorRoot;      /* the mirrored texture this one is, or is a view of; nil for none */
- (id)aliothMirrorBuffer;                       /* the no-copy buffer it lies in; nil */
- (BOOL)aliothMirrorRows:(void *)bytes stride:(NSUInteger)stride origin:(const unsigned *)origin
		    size:(const unsigned *)size level:(NSUInteger)level slice:(NSUInteger)slice write:(BOOL)write;
/* Not part of MTLTexture: the depth or stencil aspect of this texture, one float and one
 * byte per texel. Metal's own -getBytes: has no aspect to name and the compiler library
 * refuses a depth texture through it by name, so a caller that wants to know what a depth
 * buffer holds asks for an aspect here instead. Either pointer may be NULL. */
- (BOOL)aliothReadDepth:(float *)depth
		 stencil:(uint8_t *)stencil
	      fromRegion:(MTLRegion)region;
@end

@interface AliothMetalSampler : _MTLSamplerState {
	struct rwa_sampler *_sampler;
	MTLSamplerDescriptor *_descriptor;      /* (the K40's) a copy: what a per-binding lod range is applied to */
	NSMutableDictionary *_clamped;          /* ... and the samplers made for those ranges, by "min max" */
}
@property (readonly) struct rwa_sampler *mesaSampler;
/* (2026-12-22, #11) the descriptor it was made from, for metal_stats=1's census */
@property (readonly) MTLSamplerDescriptor *aliothDescriptor;
/* (the K40's) this sampler with its lod range replaced by a binding's -- itself when the range is its own */
- (id)aliothWithLodMin:(float)lodMin max:(float)lodMax;
@end

@interface AliothMetalDepthStencilState : _MTLDepthStencilState {
	struct rwa_depth_stencil *_state;
	BOOL _readsDepth, _writesDepth, _readsStencil, _writesStencil;
	char _summary[160];                     /* (2026-12-22, #11) the descriptor in short, for the census */
}
@property (readonly) struct rwa_depth_stencil *mesaDepthStencil;
@property (readonly) const char *aliothSummary;
- (instancetype)initWithAliothDevice:(AliothMetalDevice *)device
				state:(struct rwa_depth_stencil *)state
			   descriptor:(MTLDepthStencilDescriptor *)descriptor;
@end

/*
 * MTLArgumentEncoder. Not a writer: the records live in the compiler library with the
 * destination buffer, because the frontend has already resolved every member of every set
 * to a binding and Metal's 8-byte handles are an Apple GPU's descriptors (air_metal.h).
 * The implementation below carries the whole of why.
 */
@interface AliothMetalArgumentEncoder : NSObject
- (instancetype)initWithAliothDevice:(AliothMetalDevice *)device
			       layout:(const struct rwa_argbuf_layout *)layout
			   fromModule:(BOOL)fromModule;
/* Not part of MTLArgumentEncoder: the mapping between Metal's [[id(n)]] and the index the
 * GPU is programmed with, so a test can read it back instead of trusting it. */
- (NSUInteger)aliothMemberCount;
- (NSUInteger)aliothMetalIndex;
- (BOOL)aliothMember:(NSUInteger)i id:(NSUInteger *)mid kind:(NSUInteger *)kind
		index:(NSUInteger *)index;
@end

@interface AliothMetalBuffer : _MTLResource {
	AliothMetalDevice *_owner;
	io_connect_t _gpu;        /* not owned: the device holds it */
	uint32_t _handle;         /* set on the kernel path only */
	uint64_t _iova;
	void *_contents;
	NSUInteger _length;
	struct rwa_buffer *_mesa; /* set instead when the memory came from Mesa */
	int _responsibleProcess;  /* what <MTLResourceSPI> calls the owner, for accounting */
	/* (12-09, W9 A3.2) metal_nocopy=1: a -newBufferWithBytesNoCopy: MIRROR -- the caller's pages, which -contents
	 * answers, while _mesa / _contents are the GPU's copy of them; their deallocator; managed storage's range
	 * -didModifyRange: named since the last upload; the serials of alioth_mirror_*; the textures laid over it (not
	 * retained: each takes itself out as it goes) */
	void *_caller;
	void (^_callerFree)(void *, NSUInteger);
	BOOL _managed;
	NSUInteger _dirtyFrom, _dirtyTo;
	uint64_t _mirrorSerial[2];
	CFMutableSetRef _mirrorTextures;
	uint64_t _accounted;      /* (2026-12-10, W10 P7.1) its bytes in alioth_allocated, given back at -dealloc */
	id _heap;                 /* (W10 P7.1, metal_honest_caps=1) the heap it was made from, retained; nil */
	uint64_t _heapBytes;      /* ... and what the heap counted for it (its own measure), given back */
}
@property (readonly) struct rwa_buffer *mesaBuffer;
- (instancetype)initWithDevice:(AliothMetalDevice *)device
			   gpu:(io_connect_t)gpu
			length:(NSUInteger)length;
/* (12-09, metal_nocopy=1) this buffer made the GPU's copy of `bytes` (its length), which -contents answers from now on */
- (BOOL)aliothMirror:(void *)bytes managed:(BOOL)managed deallocator:(void (^)(void *, NSUInteger))deallocator;
- (BOOL)aliothIsMirror;
- (void *)aliothGPUContents;    /* the memory the GPU reads: _contents, a mirror's GPU copy too */
- (void)aliothMirrorAdd:(id)texture;
- (void)aliothMirrorRemove:(id)texture;
- (void)aliothMirrorSettleTextures;     /* under alioth_mirror_lock: the textures over it copied back if they must be */
/* (W10 P7.1, metal_honest_caps=1) made from this heap: -heap answers it, and its bytes go back to it at -dealloc */
- (void)aliothSetHeap:(id)heap bytes:(uint64_t)bytes;
@end

@interface AliothMetalTexture (AliothMirrorSync)
/* (12-10, W10 P4.2) inside a run, under alioth_mirror_lock: this texture over a no-copy buffer and the buffer's GPU
 * copy brought into step -- `into`: its texels into the buffer's copy; else the buffer's copy into its texels */
- (BOOL)aliothMirrorSync:(BOOL)into;
@end

/*
 * (12-09, W9 A3.2) Boot-arg metal_nocopy=1: memory the CALLER allocated, served as Metal promises it -- a MIRROR.
 *
 * -newBufferWithBytesNoCopy:length:options:deallocator: answered nil (the kernel maps no caller's pages into the GPU),
 * and one caller does not look: CI::MetalContext::set_bitmap_destination (CoreImage 0x194b1dd2c) wraps a -render:toBitmap:
 * bitmap of whole pages that way, lays a texture over the buffer (-newTextureWithDescriptor:offset:bytesPerRow:), keeps
 * the nil as its destination, and the bitmap is never written (System Check's pix.ci: 64x64 RGBAf outputs empty). With
 * the boot-arg such a buffer is the caller's pages -- what -contents answers -- AND a buffer of the compiler library's,
 * which is what the GPU binds; a texture over it, or over -newTextureWithBytesNoCopy:'s pages, is an ordinary texture of
 * the library's standing for the texels there (rows of the caller's length). The two are kept in step around the GPU:
 *
 *   - when a command buffer RUNS (in its queue's order), every mirror its draws, dispatches and blits name is filled
 *     from the caller's memory: a shared buffer whole (the processor may have written any of it), a managed one in the
 *     range -didModifyRange: named, a texture by -replaceRegion:'s road (the library orders it after the GPU's earlier
 *     use). An earlier command buffer's writes not copied back yet are first waited for and copied back -- of the
 *     object itself and of everything over the same pages (a buffer and the textures over it) -- so they are not lost;
 *   - once the GPU has FINISHED a command buffer, before its status, its waiters and its completed handlers hear of it,
 *     every mirror it may have written is copied back into the caller's memory: a buffer bound where the pipeline's
 *     reflection says its function stores (a kernel's, or a vertex or fragment function's), a blit's destination, a
 *     render pass's attachment, a texture a function stores to. A buffer only read -- vertices, indices, an indirect
 *     draw's arguments, a constant block -- is never copied back, so the processor may go on writing its other parts
 *     (a ring of per-frame constants) while the GPU reads one.
 *
 * Metal's rules are kept: page-aligned address and length (refused by name otherwise), shared or managed storage only,
 * the deallocator called when the buffer goes. The cost is two copies of what is used a command buffer, which Apple's
 * unified memory does not pay: right before fast. Without the boot-arg: nil, as before (and said).
 *
 * (12-10, W10 P4.3) What a command buffer reaches only through an argument buffer takes part too: a resource an encoder
 * names with -useResource: / -useResources: is filled before the run and, when the usage has MTLResourceUsageWrite,
 * copied back after it; a mirror encoded into an argument buffer (an MTLArgumentEncoder's -setBuffer: / -setTexture:)
 * is filled whenever a work binds that argument buffer (alioth_arg_holders). Not seen: a mirror inside an argument
 * buffer that is itself inside an argument buffer and not named by -useResource:. (-useHeap: names none: a heap's
 * allocations are its own, and no no-copy buffer comes from a heap.)
 *
 * (12-10, W10 P4.2) A no-copy buffer and a texture over it -- or two textures over it -- used in ONE command buffer:
 * each still has a GPU copy of its own, and the buffer's is the one the others are kept in step with between works
 * (-[AliothMetalCommandBuffer aliothMirrorStep:]): before a work that names one of them, a texture another work wrote
 * since is copied into the buffer's GPU copy, and a texture the work names that lacks what the buffer's copy was
 * given since is copied from it -- the processor's road for a blit between a buffer and a texture (the buffer's GPU
 * work waited for, the texture's by the library's own read and write). After the run only what holds the last writes
 * is copied back: the buffer, then a texture written after the buffer was last given its texels. The library has no
 * texture over a buffer's memory (only over an IOSurface), so this is two copies kept in step, not one.
 */
@protocol AliothMirror
- (uint64_t *)aliothMirrorSerials;      /* [0]: the last command buffer run that may write it; [1]: copied back up to */
- (void)aliothMirrorUpload;             /* the caller's bytes into the GPU's copy (under alioth_mirror_lock) */
- (void)aliothMirrorCopyBack:(BOOL)wait;        /* the GPU's copy into the caller's bytes; wait: for its writes first */
@end

@interface AliothMetalBuffer (AliothMirror) <AliothMirror>
@end
@interface AliothMetalTexture (AliothMirror) <AliothMirror>
@end

/* recursive: a texture let go of while it is held takes itself out of its buffer's set under it */
static pthread_mutex_t alioth_mirror_lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;
static unsigned alioth_mirrors;         /* mirrored buffers and textures alive (__atomic_*): none, none looked for */
static uint64_t alioth_mirror_serial;   /* under alioth_mirror_lock: the last command buffer run that used one */
static __thread unsigned alioth_running;        /* this thread runs a command buffer's work (-aliothRun) */
static NSUInteger alioth_texel_bytes(NSUInteger format);

/*
 * (12-10, W10 P4.3) The mirrors encoded into each argument buffer of ours (an MTLArgumentEncoder's destination): the
 * argument buffer -> a set of mirrors, neither retained -- a mirror takes itself out of every set as it goes, an
 * argument buffer its own set -- and everything under alioth_mirror_lock, where a command buffer's run reads a set
 * (-aliothMirrorHeldBy:) and takes what it finds with -_tryRetain (one going already is passed over).
 */
static CFMutableDictionaryRef alioth_arg_holders;
static unsigned alioth_arg_holders_n;           /* how many it holds (__atomic_*): none, none looked for */

static void
alioth_arg_mirror_add(id holder, id m)
{
	CFMutableSetRef set;

	if (holder == nil || m == nil) {
		return;
	}
	pthread_mutex_lock(&alioth_mirror_lock);
	if (alioth_arg_holders == NULL) {
		alioth_arg_holders = CFDictionaryCreateMutable(NULL, 0, NULL, &kCFTypeDictionaryValueCallBacks);
	}
	set = alioth_arg_holders == NULL ? NULL : (CFMutableSetRef)CFDictionaryGetValue(alioth_arg_holders, (const void *)holder);
	if (set == NULL && alioth_arg_holders != NULL && (set = CFSetCreateMutable(NULL, 0, NULL)) != NULL) {
		CFDictionarySetValue(alioth_arg_holders, (const void *)holder, set);
		CFRelease(set);         /* (the dictionary holds it) */
		__atomic_store_n(&alioth_arg_holders_n, (unsigned)CFDictionaryGetCount(alioth_arg_holders), __ATOMIC_RELAXED);
	}
	if (set != NULL) {
		CFSetAddValue(set, (const void *)m);
	}
	pthread_mutex_unlock(&alioth_mirror_lock);
}

static void
alioth_arg_forget_in(const void *key, const void *value, void *m)
{
	(void)key;
	CFSetRemoveValue((CFMutableSetRef)value, m);
}

/* a mirror going: out of every argument buffer's set */
static void
alioth_arg_forget_mirror(id m)
{
	if (__atomic_load_n(&alioth_arg_holders_n, __ATOMIC_RELAXED) == 0) {
		return;
	}
	pthread_mutex_lock(&alioth_mirror_lock);
	if (alioth_arg_holders != NULL) {
		CFDictionaryApplyFunction(alioth_arg_holders, alioth_arg_forget_in, (void *)m);
	}
	pthread_mutex_unlock(&alioth_mirror_lock);
}

/* an argument buffer going: its set */
static void
alioth_arg_forget_holder(id holder)
{
	if (__atomic_load_n(&alioth_arg_holders_n, __ATOMIC_RELAXED) == 0) {
		return;
	}
	pthread_mutex_lock(&alioth_mirror_lock);
	if (alioth_arg_holders != NULL) {
		CFDictionaryRemoveValue(alioth_arg_holders, (const void *)holder);
		__atomic_store_n(&alioth_arg_holders_n, (unsigned)CFDictionaryGetCount(alioth_arg_holders), __ATOMIC_RELAXED);
	}
	pthread_mutex_unlock(&alioth_mirror_lock);
}

/* NSObject's own (objc4): a retain that fails, instead of resurrecting, for an object whose last release is under way */
@interface NSObject (AliothTryRetain)
- (BOOL)_tryRetain;
@end

static BOOL
alioth_try_retain(id m)
{
	static int has = -1;

	if (has < 0) {
		has = [NSObject instancesRespondToSelector:@selector(_tryRetain)] ? 1 : 0;
	}
	if (!has) {
		RW_ONCE("metal_nocopy: this runtime's NSObject has no -_tryRetain; mirrors reached only through an argument "
			"buffer are not filled (name them with -useResource:)\n");
		return NO;
	}
	return [m _tryRetain];
}

static BOOL
alioth_nocopy_on(void)
{
	static dispatch_once_t once;
	static BOOL on;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;
		const char *at;

		/* (12-10) a DEFAULT now (all six pix.nocopy cases pass on the phone): metal_nocopy=0 turns it off */
		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0)
			args[0] = '\0';
		(void)at;
		if (!bootarg_off(args, "metal_nocopy")) {
			on = YES;
			rw_print("metal_nocopy=1: -newBufferWithBytesNoCopy: and textures over its buffers or over "
			         "-newTextureWithBytesNoCopy:'s pages are served as mirrors (the GPU's copy filled before each "
			         "command buffer that uses them, written back after one that may write them)\n");
		}
	});
	return on;
}

/* (12-09, metal_nocopy=1) the bytes of a buffer as the GPU has them, for the processor's reads and writes inside a command
 * buffer (a blit by the processor, an indirect draw's arguments): a mirror's GPU copy, else its contents */
static char *
alioth_gpu_bytes(id buffer)
{
	if ([buffer isKindOfClass:[AliothMetalBuffer class]]) {
		return [(AliothMetalBuffer *)buffer aliothGPUContents];
	}
	return [buffer respondsToSelector:@selector(contents)] ? (char *)[buffer contents] : NULL;
}

/* under alioth_mirror_lock: m's GPU writes not copied back yet (an earlier command buffer's), waited for and copied */
static void
alioth_mirror_settle_one(id m)
{
	uint64_t *s = [m aliothMirrorSerials];

	if (s[0] > s[1]) {
		[m aliothMirrorCopyBack:YES];
		s[1] = s[0];
	}
}

/* ... and the same for everything over the same pages: a no-copy buffer, then each texture over it */
static void
alioth_mirror_settle(id m)
{
	id buffer = [m isKindOfClass:[AliothMetalBuffer class]] ? m : [m aliothMirrorBuffer];

	if (buffer == nil) {
		alioth_mirror_settle_one(m);
		return;
	}
	alioth_mirror_settle_one(buffer);
	[buffer aliothMirrorSettleTextures];
}

/* (12-09, metal_nocopy=1) a texture over `base + offset` of caller memory (rows of `row` bytes) -- a no-copy buffer's, or
 * pages of its own with their deallocator: an ordinary texture of the device's, marked as that memory's GPU copy */
static id
alioth_mirror_texture(id device, MTLTextureDescriptor *d, char *base, NSUInteger length, NSUInteger offset,
    NSUInteger row, id buffer, void (^deallocator)(void *, NSUInteger))
{
	NSUInteger format = [d pixelFormat], texel = alioth_texel_bytes(format), type = [d textureType];
	NSUInteger w = [d width], h = MAX([d height], (NSUInteger)1);
	BOOL zs = format >= 250 && format <= 262;       /* (Depth16Unorm .. X24_Stencil8: no texels to copy as bytes) */

	if (base == NULL || texel == 0 || zs || format == ALIOTH_YCBCR8_420_2P || [d mipmapLevelCount] > 1 ||
	    [d sampleCount] > 1 || [d depth] > 1 || [d arrayLength] > 1 || w == 0 ||
	    (type != MTLTextureType2D && type != MTLTextureType1D && type != MTLTextureTypeTextureBuffer) ||
	    row < w * texel || offset > length || (h - 1) * row + w * texel > length - offset) {
		RW_AGAIN("metal_nocopy: a texture over %s refused -- pixel format %lu (%lu bytes a texel), %lux%lu, type %lu, %lu "
			 "levels, %lu samples, rows of %lu bytes at offset %lu of %lu: one level of a 1D or 2D texture whose "
			 "texels are whole bytes, colour, inside the memory\n", buffer != nil ? "a no-copy buffer" :
			 "the caller's pages", (unsigned long)format, (unsigned long)texel, (unsigned long)w, (unsigned long)h,
			 (unsigned long)type, (unsigned long)[d mipmapLevelCount], (unsigned long)[d sampleCount],
			 (unsigned long)row, (unsigned long)offset, (unsigned long)length);
		return nil;
	}
	AliothMetalTexture *made = [device newTextureWithDescriptor:d];

	if (made == nil) {
		return nil;     /* (the device said why) */
	}
	[made aliothMirrorBytes:base + offset row:row texel:texel buffer:buffer offset:offset length:length
		    deallocator:deallocator];
	return made;
}

/*
 * (2026-12-13) Metal's own discovery, boot-arg metal_plugin=1 (src/alioth_metal_plugin.m): the plug-in calls this just
 * before it hands Metal an AliothMetalDevice to start, and the next -initWithAcceleratorPort: on this thread then
 * answers nil where the compiler library did not open -- a device that refuses every pipeline is no device for a process
 * that never had one (ca_metal=1 decides the same, alioth_ca_metal_register). Once: an application's own registration
 * after it (inject_ui.c, when Metal found nothing) starts the device as it always did.
 */
static __thread BOOL alioth_plugin_strict;

__attribute__((visibility("default"))) void alioth_metal_plugin_strict_once(void);

__attribute__((visibility("default"))) void
alioth_metal_plugin_strict_once(void)
{
	alioth_plugin_strict = YES;
}

@implementation AliothMetalDevice

- (int)hmHeapSnapshotV1:(void *)out length:(uint32_t)bytes options:(uint32_t)options
{
	return hm_snapshot(out, bytes, options);
}

+ (void)load
{
	ensure_spi(self);
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
	static pthread_once_t inspection = PTHREAD_ONCE_INIT;
	pthread_once(&inspection, alioth_heap_setup);
	BOOL strict = alioth_plugin_strict;     /* (taken whatever comes next: once) */

	alioth_plugin_strict = NO;
	ensure_spi([self class]);

	self = [super init];
	if (self == nil) {
		return nil;
	}
	_acceleratorService = port;
	if (port != IO_OBJECT_NULL) {
		IOObjectRetain(port);
	}

	/* The gpu this driver would actually drive. Not fatal if it is absent: the port
	 * starts the Adreno only with the boot argument gpu=1, and a device object that
	 * cannot allocate is still the thing under test until the resource layer exists. */
	io_service_t gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));

	_gpu = IO_OBJECT_NULL;
	if (gpu == IO_OBJECT_NULL) {
		rw_print("no HakiosGPU service (the gpu was not started)\n");
	} else {
		kern_return_t kr = IOServiceOpen(gpu, mach_task_self(), 0, &_gpu);

		rw_print("HakiosGPU client %s (%#x)\n",
		         kr == KERN_SUCCESS ? "opened" : "refused", kr);
		IOObjectRelease(gpu);
	}

	/* And the compiler, if it is there. Its absence is not fatal: the device still has to
	 * exist and answer, it just cannot make a pipeline (and says so when asked). */
	if (mesa_available()) {
		char why[256] = { 0 };

		/* (the K40's, 11-16) where ir3's shader disk cache lives (tools/mesa/ir3-disk-cache-darwin.patch): the
		 * application's own Library/Caches, at most 64 MB -- the data volume is in memory. Boot-arg mesa_cache=0: none.
		 * Read when the screen is made, so set before device_open. */
		alioth_shader_cache_env();
		alioth_w11_setup();     /* (2026-12-10, W11 A1: metal_nodefer's variable is read at freedreno's first submit) */
		_mesa = mesa.device_open(why, sizeof(why));
		alioth_stats_device = _mesa;   /* (11-17: its pipeline times in the metal_stats window) */
		rw_print("the compiler library %s\n",
		         _mesa != NULL ? mesa.device_name(_mesa) : why);
		/* (the K40's) dispatches not waited for one by one: the command buffer's flush and fence say when its
		 * work is done (-aliothDeliverHandlers, -waitUntilCompleted), as they do for its draws */
		void (*deferred)(struct rwa_device *, unsigned) =
		    (void (*)(struct rwa_device *, unsigned))dlsym(mesa.handle, "rwa_device_set_deferred");

		if (_mesa != NULL && deferred != NULL) {
			deferred(_mesa, 1);
		}
		/* (the K40's, 11-16) the library's lock given to the library, which lets go of it while it translates a
		 * module (rwa_device_set_lock): a pipeline made on one thread no longer stops every other thread's commits
		 * for the whole AIR -> NIR translation */
		void (*set_lock)(struct rwa_device *, void (*)(void *), void (*)(void *), void *) =
		    (void (*)(struct rwa_device *, void (*)(void *), void (*)(void *), void *))dlsym(mesa.handle,
		    "rwa_device_set_lock");

		if (_mesa != NULL && set_lock != NULL) {
			set_lock(_mesa, alioth_gpu_take, alioth_gpu_give, NULL);
		}
		/* (the K40's, 11-13) indexed draws' indices no longer walked on the processor (the library's
		 * index_range: a write-combined read of every index, the larger part of a draw's cost);
		 * boot-arg metal_index_walk=1 walks them all again, for comparisons */
		void (*index_walk)(struct rwa_device *, unsigned) =
		    (void (*)(struct rwa_device *, unsigned))dlsym(mesa.handle, "rwa_device_set_index_walk");

		if (_mesa != NULL && index_walk != NULL) {
			char args[1024] = "";
			size_t len = sizeof(args) - 1;
			unsigned walk = sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 &&
			                strstr(args, "metal_index_walk=1") != NULL;

			index_walk(_mesa, walk);
			if (walk) {
				rw_print("indexed draws: every index walked on the processor (metal_index_walk=1)\n");
			}
		}
	}
	if (strict && _mesa == NULL) {
		rw_print("found by Metal's discovery (metal_plugin=1) without the compiler library: no device for this "
		         "process\n");
		[self release];         /* (after -[_MTLDevice init]: -dealloc closes the GPU client and the service) */
		return nil;
	}
	alioth_stats_setup();
	alioth_listener_fix();
	/* (the K40's, 11-15) MPS's image kernels applications make, done by this port: src/alioth_mps.m */
	extern void alioth_mps_install(void);
	alioth_mps_install();

	/* The struct Metal reads out of this device by raw pointer, filled here rather than on
	 * demand: the pointer is handed out without a lock, from whichever thread a renderer
	 * happens to be on, and here is the one moment when nobody can have asked yet. The
	 * name is Apple's own rule for a device that declines -- its -name with the spaces
	 * taken out (0x181a3ca0c) -- but the bytes are COPIED, which Apple's branch does not
	 * need to do: it keeps the autoreleased -UTF8String in a struct on its own stack and is
	 * done with it nine instructions later, while this one is answered to callers for as
	 * long as the device lives. See -targetDeviceInfo. */
	NSString *plain = [[self name] stringByReplacingOccurrencesOfString:@" "
								 withString:@""];
	const char *bytes = [plain UTF8String];

	snprintf(_targetName, sizeof(_targetName), "%s", bytes != NULL ? bytes : "");
	_target.target = 0;
	_target.version = 0;
	_target.name = _targetName;
	rw_print("targetDeviceInfo answers {0, 0, \"%s\"} -- _MTLDevice's own entry "
	         "answers NULL and Metal reads it without looking, so the precompiled pipelines "
	         "this device will be asked for are pipelines.%s\n", _target.name, _target.name);
	return self;
}

- (struct rwa_device *)mesaDevice
{
	return _mesa;
}

- (void)dealloc
{
	if (_mesa != NULL) {
		alioth_mlpool_forget(_mesa);    /* (2026-12-22, metal_memoryless_pool=1: what it kept of this device's) */
		mesa.device_close(_mesa);
	}
	if (_gpu != IO_OBJECT_NULL) {
		IOServiceClose(_gpu);
	}
	if (_acceleratorService != IO_OBJECT_NULL) {
		IOObjectRelease(_acceleratorService);
	}
	[super dealloc];
}

/* The profile is what -[_MTLDevice initLimits] switches on, and it was swept on the device:
 * 0, 1 and 4 to 9 fill the limits table, while 2, 3 and 10 to 12 abort inside Apple on
 * `_limits.maxColorAttachments > 0`. 0 is taken because it is the lowest that works and
 * because its table (31 buffers, 16 samplers, 512 threads per threadgroup, 16 KB of
 * threadgroup memory, 8192 textures) is a plausible floor for this Adreno.
 *
 * "Which profile the hardware deserves is a separate question, to be answered when something
 * is drawn" -- and something has now been drawn, so here is the answer so far. This number is
 * the ONLY input Apple has for what this device supports: -[_MTLDevice initGPUFamilySupport]
 * switches on it and pushes a list of MTLGPUFamily into the vector that -supportsFamily:
 * searches. Profile 0 pushes Apple1 and Common1 and nothing else.
 *
 * That is why SpringBoard cannot start. Siri's orb prewarms an MPSImageGaussianBlur, and
 * MPSDevice::GetMPSDevice is a descending ladder of -supportsFamily: from Apple8 (1008) down
 * to Apple2 (1002) which returns NULL when none answers. It never asks about Apple1 -- the
 * constant 0x3e9 is nowhere in that function -- so the one family we claim is the one family
 * it does not want, and the process aborts in MPSKernel with "Failed to get MPSDevice"
 * (docs/metal.md 10.47). Profile 1 is the lowest that pushes Apple2.
 *
 * So the profile is a boot-arg (metal_profile=N), not because it should stay configurable but
 * because the cost of each step up has to be measured rather than argued: every family claimed
 * is a promise, and some of those promises this driver cannot keep. Answering LESS is not the
 * safe direction either -- an empty family vector makes
 * +[MTLFXSpatialScalerDescriptor supportsDevice:] take this for a discrete GPU and say yes
 * unconditionally -- so there is no answer here that is safe by default, only one that is
 * measured. Apple's own A11 driver answers 5.
 *
 * (the K40, 11-09) The whole ladder, read out of iOS 16.5's -initGPUFamilySupport (a jump table on the
 * profile, each rung adding to the one below): 0 Apple1 Common1; 1 + Apple2 (ASTC); 2 and 3 abort; 4 + Apple3
 * Common2 (Common2 promises tessellation, which this driver has not); 5 + Apple4 (tile shaders, imageblocks,
 * raster order groups: not here either); 6 + Apple5 Common3; 7 + Apple6 Metal3; 8 + Apple7; 9 + Apple8.
 */
/*
 * (the K40's) MPS asks the device's families through this -- MPSDevice::GetMPSDevice, Apple8 down to Apple2 -- and is
 * told none. MPSImage's and MPSNeuralNetwork's kernels are not in the system as AIR (iOS 16.5's IPSW has a metallib for
 * MPSFunctions, MPSMatrix and MPSRayIntersector only; an AGX device's driver supplies the rest), so with Apple2
 * claimed a Gaussian blur made on this device aborted in MPSDevice::GetLibrary (System Check metal.mps, 2026-11-10).
 * Told no family, MPSSupportsMTLDevice answers NO: Core Image and careful applications take their own roads, as at
 * profile 0. Every other caller is answered from the feature profile (Apple2: ASTC for engines).
 */
- (BOOL)supportsFamily:(MTLGPUFamily)family
{
	Dl_info info;

	if (dladdr(__builtin_return_address(0), &info) != 0 && info.dli_fname != NULL &&
	    strstr(info.dli_fname, "/MPSCore.framework/") != NULL) {
		return NO;
	}
	/*
	 * (2026-12-10, W10 P7.1) metal_honest_caps=1: no family past what the default profile claims, whatever
	 * metal_profile= says -- Apple1, Apple2 and Common1 and nothing else. Every family above promises something this
	 * driver refuses: Common2 and Apple3 tessellation, Apple4 tile shaders / imageblocks / raster order groups, Apple5
	 * multiple viewports and layered rendering, Apple6 and up function pointers, ray tracing and sparse textures, Metal3
	 * mesh shaders, Mac2 BC textures. Apple's feature queries are worked out from this answer (_MTLDeviceFeatureQueries
	 * asks it), so this one line keeps all of them at profile 1's.
	 */
	if (alioth_honest_caps() && family != MTLGPUFamilyApple1 && family != MTLGPUFamilyApple2 &&
	    family != MTLGPUFamilyCommon1) {
		return NO;
	}
	return [super supportsFamily:family];
}

/* (2026-12-10, W10 P7.1) metal_honest_caps=1: the feature sets of iOS GPU families 1 and 2 only (A7 and A8, which
 * profile 1's Apple1 and Apple2 are), for the reason -supportsFamily: gives -- family 3 is tessellation. Off: Apple's
 * answer (the System Check log of 12-09 has iOS_GPUFamily1_v1 .. 2_v5 at profile 1). */
- (BOOL)supportsFeatureSet:(MTLFeatureSet)set
{
	if (alioth_honest_caps()) {
		switch ((NSUInteger)set) {
		case 0: case 2: case 5: case 8: case 12:    /* iOS_GPUFamily1_v1 .. v5 */
		case 1: case 3: case 6: case 9: case 13:    /* iOS_GPUFamily2_v1 .. v5 */
			break;
		default:
			return NO;
		}
	}
	return [super supportsFeatureSet:set];
}

- (NSUInteger)featureProfile
{
	static NSUInteger profile = (NSUInteger)-1;

	if (profile == (NSUInteger)-1) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		/* (the K40's) 1 since 11-09: Apple2 (ASTC, which the driver samples natively; MPS answers) measured with no
		 * test lost -- Metal tab 57, GPU tab 83/83 -- once Core Image's Metal road worked (unbound samplers, shadow
		 * textures). metal_profile=0 claims Apple1 alone again */
		profile = 1;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
		    (at = strstr(args, "metal_profile=")) != NULL && (at == args || at[-1] == ' ')) {
			profile = (NSUInteger)strtoul(at + strlen("metal_profile="), NULL, 10);
		}
		rw_print("feature profile %lu, which is what Metal reads this device's "
		         "whole capability surface out of (metal_profile= to change it; 0 claims Apple1 "
		         "alone, 1 adds Apple2, which is the lowest rung MPS asks about)\n",
		         (unsigned long)profile);
	}
	return profile;
}

/* A placeholder, and named as one: nothing has yet measured what the kernel's gemNew will
 * give in one allocation. It only has to be non-zero for initLimits to accept it. */
- (uint64_t)maxBufferLength
{
	return 256ULL << 20;
}

/*
 * The render pipeline, by the same rule as the compute one: both of _MTLDevice's entry points
 * go through its nil -compiler, so a driver that leaves them alone gets nil and no reason.
 *
 * One asymmetry is deliberate and is the measured road rather than a shortcut. When the
 * descriptor names no vertex function, the compiler library supplies a pass-through vertex
 * stage over the whole attachment -- which is exactly how air_run has drawn every fragment
 * shader of the corpus, 255 of them compared pixel by pixel (docs/air.md). A descriptor that
 * does name one passes both modules and nothing is generated.
 */
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
				     error:(NSError **)error
{
	HM_SCOPE(HM_RENDER);
	static SEL bitcode;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	if (descriptor == nil) {
		return [self fail:error with:@"no render pipeline descriptor"];
	}
	if (_mesa == NULL) {
		return [self fail:error with:@"there is no GPU compiler here: either the Adreno "
					     @"was not started (gpu=1) or libhakios.air.dylib is "
					     @"missing or older than this driver"];
	}
	if (mesa.render_create == NULL) {
		/* The order of these two matters: the first version asked about render_create
		 * first and would have told a caller that a library which never loaded "can
		 * compute but not yet draw", which is a sentence about a library that is not
		 * there. */
		return [self fail:error with:@"this compiler library can compute but not yet "
					     @"draw"];
	}
	/* (2026-12-10, W10 P7.1) linked functions: counted; refused only with metal_strict=1 */
	if (alioth_linked_functions(self, _cmd, descriptor)) {
		return [self fail:error with:@"metal_strict=1: this pipeline links functions (function pointers, function "
					     @"tables, binary functions), which this driver does not implement"];
	}

	id vertex = [descriptor vertexFunction];
	id fragment = [descriptor fragmentFunction];

	/* (the K40's) no fragment function is Metal's depth-only pipeline -- a shadow map, a depth prepass -- and the
	 * compiler library makes an empty fragment stage for it (rwa_render_create with no fragment module, which it
	 * refuses with a colour attachment); this driver refused every such pipeline until 11-09 */
	if ((fragment != nil && ![fragment respondsToSelector:bitcode]) ||
	    (vertex != nil && ![vertex respondsToSelector:bitcode])) {
		return [self fail:error with:@"a function in this descriptor does not answer "
					     @"bitcodeData, so its AIR cannot be read"];
	}
	NSData *fragment_air = fragment != nil ? ((NSData *(*)(id, SEL))objc_msgSend)(fragment, bitcode) : nil;
	NSData *vertex_air = vertex != nil ?
	    ((NSData *(*)(id, SEL))objc_msgSend)(vertex, bitcode) : nil;

	if (fragment != nil && (fragment_air == nil || [fragment_air length] == 0)) {
		return [self fail:error with:@"the fragment function has no bitcode"];
	}

	struct rwa_render_shape shape = { .sample_count = (unsigned)[descriptor sampleCount] };

	/*
	 * THE COLOUR ATTACHMENTS, each one's format AND ITS BLEND STATE.
	 *
	 * The blend half is what the home screen was missing: with no blend state in the
	 * contract the library made every pipeline opaque, and CoreAnimation composites with
	 * PREMULTIPLIED ALPHA -- so a label layer whose background is transparent black was
	 * drawn as opaque black, which is the black box behind every icon name in the
	 * photographs.
	 *
	 * All eight are read, as the formats are, and for the same reason: Apple's array
	 * answers -objectAtIndexedSubscript: for every index in range and an attachment an
	 * application never touched holds Apple's own defaults -- blendingEnabled NO,
	 * writeMask All, the factors One and Zero, both operations Add (MTLRenderPipeline.h).
	 * Nothing is interpreted here. Every number goes across as Metal's own and the
	 * library maps the three enumerations by table, because a cast between them is wrong:
	 * MTLBlendFactor and pipe_blendfactor agree on two of nineteen values and
	 * MTLColorWriteMask's bits run in the opposite order to Gallium's colormask.
	 *
	 * `color_blend_count` is set to eight -- all eight entries filled in -- and NOT to
	 * the attachment count: a zero there means "this shape carries no blend state at
	 * all", which is the old opaque behaviour, and that is a thing this driver must never
	 * say by accident.
	 */
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *attachment =
		    [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		unsigned format = attachment != nil ? (unsigned)[attachment pixelFormat] : 0;

		shape.color_format[i] = format;
		if (format != 0) {
			shape.color_count = i + 1;
		}
		if (attachment == nil) {
			/* an array that answered nil has no defaults to pass on, so this
			 * entry says what Metal's own untouched descriptor says: no
			 * blending, every channel written */
			shape.color_blend[i].write_mask = 0xf;   /* MTLColorWriteMaskAll */
			continue;
		}
		shape.color_blend[i].blending_enabled =
		    [attachment isBlendingEnabled] ? 1 : 0;
		shape.color_blend[i].rgb_blend_operation =
		    (unsigned)[attachment rgbBlendOperation];
		shape.color_blend[i].alpha_blend_operation =
		    (unsigned)[attachment alphaBlendOperation];
		shape.color_blend[i].source_rgb_blend_factor =
		    (unsigned)[attachment sourceRGBBlendFactor];
		shape.color_blend[i].destination_rgb_blend_factor =
		    (unsigned)[attachment destinationRGBBlendFactor];
		shape.color_blend[i].source_alpha_blend_factor =
		    (unsigned)[attachment sourceAlphaBlendFactor];
		shape.color_blend[i].destination_alpha_blend_factor =
		    (unsigned)[attachment destinationAlphaBlendFactor];
		shape.color_blend[i].write_mask = (unsigned)[attachment writeMask];
	}
	shape.color_blend_count = 8;
	/*
	 * And the measurement this was built to make: what the window server actually asks
	 * for, one line per attachment it has, printed BEFORE the library can refuse any of
	 * it. These are Metal's own numbers, so `blend 1 rgb 1/5 op 0 alpha 1/5 op 0` is
	 * premultiplied source-over (One, OneMinusSourceAlpha, Add) and `blend 1 rgb 4/5` is
	 * straight alpha instead -- the one distinction a boot log has to be able to make.
	 *
	 * THE LABEL IS HERE BECAUSE IT IS THE ANSWER. CoreAnimation builds a pipeline's
	 * label out of the specification it compiled: `encode_segment` emits a `B<mnemonic>`
	 * segment IF AND ONLY IF the fixed-function blend mode is not its "none" value
	 * (0x36), so `com.apple.coreanimation.draw.PBGRABsovXm_...` is a pipeline whose
	 * blending this descriptor carries and `com.apple.coreanimation.draw.PBGRAXm_...` is
	 * one that blends INSIDE ITS FRAGMENT SHADER and leaves this descriptor at Apple's
	 * defaults. One grep over a boot log then says which of the two the home screen is
	 * made of, which no amount of reading the enumerations can.
	 */
	bool blend_is_new = false;

	for (unsigned i = 0; i < shape.color_count; i++) {
		blend_is_new |= rw_blend_line(i, shape.color_format[i],
		                              &shape.color_blend[i]);
	}
	/* and the label, on a pipeline whose blend configuration has not been seen before:
	 * one per distinct configuration is the whole of what the label has to say, and the
	 * compositor has over a hundred of them per boot */
	if (blend_is_new) {
		NSString *label = [descriptor label];

		rw_print("blend: ... and the first such pipeline's label is %s\n",
		         label != nil ? [label UTF8String] : "(none)");
	}
	/* Keep both original formats: the library validates the pair, including whether
	 * the pass must supply a combined attachment prepared for separate textures. */
	shape.depth_format = (unsigned)[descriptor depthAttachmentPixelFormat];
	shape.stencil_format = (unsigned)[descriptor stencilAttachmentPixelFormat];
	if (shape.depth_format == MTLPixelFormatDepth32Float && shape.stencil_format == MTLPixelFormatStencil8 &&
	    (!alioth_split_zs_on() || mesa.split_zs_begin == NULL || mesa.split_zs_finish == NULL)) {
		/* (issue #19) metal_split_zs=0: refused as the library refused it before 2026-12-26 */
		const char *why = !alioth_split_zs_on() ?
		    "a depth attachment of Depth32Float and a stencil attachment of Stencil8: one texture carries both "
		    "aspects here (metal_split_zs=0; without it the two are drawn through one combined target)" :
		    "separate Depth32Float/Stencil8 requires a matching libhakios.air with split depth/stencil support";

		RW_AGAIN("this render pipeline is refused: %s\n", why);
		return [self fail:error with:[NSString stringWithUTF8String:why]];
	}

	/*
	 * THE VERTEX DESCRIPTOR, which is what the window server asked this driver for and
	 * did not get: one pipeline specification was refused 80 times with "reads vertex
	 * attributes ([[stage_in]]), and this contract carries no vertex attribute layout"
	 * (docs/metal.md 10.44, 10.45), because the layout lives here and nowhere in the AIR.
	 *
	 * Both of Metal's arrays are read whole, index by index, and passed through as
	 * Metal's own numbers -- the library decides what it can honour and refuses the
	 * rest BY NAME, which is the half this driver must not do for it: a format a6xx
	 * cannot fetch and an offset past twelve bits are both things freedreno would take
	 * silently (air_metal.h has the register fields).
	 *
	 * There is no count to read on either side. Apple's arrays answer
	 * -objectAtIndexedSubscript: for every index in range and a descriptor an
	 * application never touched holds MTLVertexFormatInvalid in every attribute, which
	 * is what the library reads as "not configured" -- so the loop is the whole array
	 * and the formats decide. The range is Apple's 31 of each, from the feature tables,
	 * and asking past it would raise.
	 */
	MTLVertexDescriptor *vd = [descriptor vertexDescriptor];

	if (vd != nil) {
		unsigned configured = 0, highest = 0;

		for (unsigned i = 0; i < RWA_MAX_VERTEX_ATTRIBUTES; i++) {
			MTLVertexAttributeDescriptor *a =
			    [[vd attributes] objectAtIndexedSubscript:i];
			unsigned format = a != nil ? (unsigned)[a format] : 0;

			if (format == 0) {
				continue;
			}
			shape.vertex_attribute[i].format = format;
			shape.vertex_attribute[i].offset = (unsigned)[a offset];
			shape.vertex_attribute[i].buffer_index = (unsigned)[a bufferIndex];
			configured++;
			if ((unsigned)[a bufferIndex] > highest) {
				highest = (unsigned)[a bufferIndex];
			}
		}
		for (unsigned k = 0; k < RWA_MAX_VERTEX_BUFFERS; k++) {
			MTLVertexBufferLayoutDescriptor *l =
			    [[vd layouts] objectAtIndexedSubscript:k];

			if (l == nil) {
				continue;
			}
			shape.vertex_layout[k].stride = (unsigned)[l stride];
			shape.vertex_layout[k].step_function = (unsigned)[l stepFunction];
			shape.vertex_layout[k].step_rate = (unsigned)[l stepRate];
		}
		if (configured > 0) {
			rw_print("this pipeline's vertex descriptor configures %u "
			         "attribute%s, the highest from buffer index %u\n", configured,
			         configured == 1 ? "" : "s", highest);
		}
	}

	char why[512] = { 0 };
	struct rwa_render_info info = { 0 };
	uint64_t made = mach_absolute_time();
	/*
	 * (2026-12-14, S2.5) metal_fnconst_fold=1: a stage whose function is a fold (AliothFoldedFunction) goes with the
	 * constants it carries (rwa_render_create_fc); a stage the library refuses to translate with them is made from
	 * Metal's own specialisation instead (alioth_fold_refused), and the pipeline asked for again -- at most twice.
	 */
	struct rwa_stage_constants vertex_fc, fragment_fc;
	BOOL vertex_fold = alioth_folded(vertex, &vertex_fc, &vertex_air);
	BOOL fragment_fold = alioth_folded(fragment, &fragment_fc, &fragment_air);
	struct rwa_render *render = NULL;

	if (mesa.render_create_fc == NULL && vertex_fold) {
		vertex_air = alioth_fold_refused(vertex, "this compiler library has no rwa_render_create_fc");
		vertex_fold = NO;
	}
	if (mesa.render_create_fc == NULL && fragment_fold) {
		fragment_air = alioth_fold_refused(fragment, "this compiler library has no rwa_render_create_fc");
		fragment_fold = NO;
	}
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		/* (a stage whose bitcode could not be had -- Metal's own specialisation failed too, said by
		 * -aliothAppleFunction -- is not made into a generated vertex stage or a depth-only pipeline) */
		if ((vertex != nil && vertex_air == nil) || (fragment != nil && fragment_air == nil)) {
			if (why[0] == '\0') {
				snprintf(why, sizeof(why), "a folded function's own specialisation by Metal failed");
			}
			break;
		}
		if (vertex_fold || fragment_fold) {
			render = mesa.render_create_fc(_mesa, vertex_air != nil ? [vertex_air bytes] : NULL,
			    vertex_air != nil ? [vertex_air length] : 0, vertex != nil ? [[vertex name] UTF8String] : NULL,
			    fragment_air != nil ? [fragment_air bytes] : NULL, fragment_air != nil ? [fragment_air length] : 0,
			    fragment != nil ? [[fragment name] UTF8String] : NULL, &shape, vertex_fold ? &vertex_fc : NULL,
			    fragment_fold ? &fragment_fc : NULL, &info, why, sizeof(why));
		} else {
			render = mesa.render_create(_mesa,
			    vertex_air != nil ? [vertex_air bytes] : NULL,
			    vertex_air != nil ? [vertex_air length] : 0,
			    vertex != nil ? [[vertex name] UTF8String] : NULL,
			    fragment_air != nil ? [fragment_air bytes] : NULL, fragment_air != nil ? [fragment_air length] : 0,
			    fragment != nil ? [[fragment name] UTF8String] : NULL, &shape, &info, why, sizeof(why));
		}
		if (render != NULL || !((vertex_fold && vertex_fc.refused) || (fragment_fold && fragment_fc.refused))) {
			break;
		}
		if (vertex_fold && vertex_fc.refused) {
			vertex_air = alioth_fold_refused(vertex, why);
			vertex_fold = NO;
		}
		if (fragment_fold && fragment_fc.refused) {
			fragment_air = alioth_fold_refused(fragment, why);
			fragment_fold = NO;
		}
	}
	if (render != NULL && (vertex_fold || fragment_fold)) {
		__atomic_fetch_add(&alioth_fold_counts[FF_PIPELINES], 1, __ATOMIC_RELAXED);
	}

	alioth_stat(ST_PIPELINE, made);         /* (the K40's, 11-16: metal_stats=1 says what making pipelines costs) */

	if (render == NULL) {
		/* PRINTED as well as returned, and RW_AGAIN because the same specification
		 * is asked for over and over: -fail: puts the sentence in an NSError and
		 * nothing more, and whether anyone ever sees it is then the caller's
		 * business -- CoreAnimation discards this error and retries. A refusal that
		 * reaches no log is a refusal nobody can grep for, which makes the whole
		 * "refused by name" discipline unobservable from a boot: one pipeline
		 * specification was declined 80 times over 42 lives of backboardd before the
		 * vertex layout existed, and that number had to be counted by hand. */
		RW_AGAIN("this render pipeline is refused: %s\n", why);
		return [self fail:error with:[NSString stringWithUTF8String:why]];
	}
	/* and what the library made of it, in GALLIUM's bits: for any mask but All, None,
	 * green|blue and red|alpha these nibbles must DIFFER from the writeMask printed
	 * above, because the two enumerations number their channels in opposite directions.
	 * A log where 0xe went in and 0xe came back is a log saying nothing reversed them. */
	if (shape.color_count > 0) {
		rw_blend_result(info.blend_enabled_mask, info.color_write_masks);
	}
	AliothMetalRenderPipeline *pipeline = [[AliothMetalRenderPipeline alloc] initWithAliothDevice:self
											       render:render
												 info:&info
											   descriptor:descriptor];

	/* (2026-12-23, metal_draw_trace=N) what its draws' lines say of it -- the stages as made (a refused fold's are
	 * Metal's own specialisation): only while the trace is on */
	if (pipeline != nil && alioth_trace_mode != TRACE_OFF) {
		[pipeline aliothTraceKeep:alioth_trace_pipe_render(&shape, vertex, vertex_air, fragment, fragment_air)];
	}
	return pipeline;
}

/* (the K40's) with Metal's reflection of what was built, which SpriteKit and SceneKit bind by:
 * AliothMetalArgument says how */
- (id)newRenderPipelineStateWithDescriptor:(id)descriptor
				   options:(NSUInteger)options
				reflection:(id *)reflection
				     error:(NSError **)error
{
	(void)options;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor error:error];

	if (reflection != NULL) {
		*reflection = state != nil ? [state aliothReflection] : nil;
	}
	return state;
}

/*
 * The asynchronous forms, and they are not a convenience: without them Metal's own versions
 * send the pipeline request to the nil compiler, return, and NEVER CALL THE HANDLER -- so an
 * application that builds a pipeline asynchronously waits for ever instead of being told no.
 * Reversing the four entry points is what turned that up (0x181aabc48 and 0x181aabccc both
 * end in a stack block handed to the compiler), and a hang is the one failure mode that
 * cannot be read out of a log.
 *
 * Building synchronously and calling the handler at once is allowed: Metal does not promise
 * the handler runs later, only that it runs.
 */
- (void)newRenderPipelineStateWithDescriptor:(id)descriptor
			   completionHandler:(void (^)(id, NSError *))handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newRenderPipelineStateWithDescriptor:(id)descriptor
				     options:(NSUInteger)options
			   completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;
	id reflection = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor
						     options:options
						  reflection:&reflection
						       error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

/*
 * (the K40's) A library from source, asynchronously: Flutter's engine (Impeller) makes an application's own fragment
 * programs this way. Metal's own form of it was never tried on this device; its synchronous form is, every round
 * (System Check's source-built kernels), so this one is made of that one and answers at once, like the pipelines above.
 */
/*
 * (2026-12-10, W11 A1) ... and now off the caller's thread, as Metal's own is (MTLCompilerService answers later, and the
 * handler may be called on any thread -- Metal's contract): the synchronous form on a global queue, then the handler
 * there. Answering at once held Flutter's raster thread 0.9-1.25 s in one compile at its launch (psample, 12-10). The
 * source is copied (a mutable string may change after the call returns); the options, the handler and this device are
 * kept by the block until it has run.
 */
- (void)newLibraryWithSource:(NSString *)source
		     options:(id)options
	   completionHandler:(void (^)(id, NSError *))handler
{
	NSString *text = [[source copy] autorelease];

	dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
		@autoreleasepool {
			NSError *error = nil;
			id library = [self newLibraryWithSource:text options:options error:&error];

			if (handler != NULL) {
				handler(library, error);
			}
			[library release];
		}
	});
}

/*
 * The mesh forms are the opposite hazard: they are NOT routed through the compiler, they ask
 * the mesh descriptor for a plain render pipeline descriptor and re-enter one of the four
 * forms above on self (0x181aabf60 and its three neighbours). Inherited, they would hand a
 * mesh pipeline to a vertex-and-fragment builder and produce something built wrong instead of
 * a refusal. Mesh shaders are an A14-and-later feature and nothing here implements them.
 */
- (id)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
				       options:(NSUInteger)options
				    reflection:(id *)reflection
					 error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	(void)alioth_refused(RF_MESH, self, _cmd, "mesh pipelines are not implemented: nil and an error");
	return [self fail:error with:@"mesh pipelines are not implemented, and the inherited "
				     @"path would have built this one as a vertex pipeline"];
}

- (void)newRenderPipelineStateWithMeshDescriptor:(id)descriptor
					 options:(NSUInteger)options
			       completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;

	(void)[self newRenderPipelineStateWithMeshDescriptor:descriptor options:options
						 reflection:NULL error:&error];
	if (handler != NULL) {
		handler(nil, nil, error);
	}
}

/*
 * (2026-12-10, W10 P7.1) TILE PIPELINES, the same hazard as the mesh forms: nothing here overrode them, so they went to
 * _MTLDevice's own, which reaches the nil -compiler (the comment over -newComputePipelineStateWithDescriptor: says
 * how) -- nil, and no reason given, and not counted. The device answers supportsTileShaders NO. Now: nil, an error
 * that says why, and the refusal counted (alioth_refused). The answer to the caller is the same nil.
 */
- (id)newRenderPipelineStateWithTileDescriptor:(id)descriptor
				       options:(NSUInteger)options
				    reflection:(id *)reflection
					 error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	(void)alioth_refused(RF_TILE, self, _cmd, "tile pipelines are not implemented: nil and an error");
	return [self fail:error with:@"tile pipelines (tile shading, imageblocks) are not implemented on this device; "
				     @"supportsTileShaders answers NO"];
}

- (void)newRenderPipelineStateWithTileDescriptor:(id)descriptor
					 options:(NSUInteger)options
			       completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;

	(void)[self newRenderPipelineStateWithTileDescriptor:descriptor options:options reflection:NULL error:&error];
	if (handler != NULL) {
		handler(nil, nil, error);
	}
}

/* A texture is Metal's descriptor handed through to the compiler library in Metal's own
 * terms; a pixel format it cannot translate is refused by name, because a format that is
 * almost right computes a wrong picture instead of failing. */
/*
 * THE SELECTORS THE PROTOCOLS DO NOT LIST, and this is the second time one of them has killed a
 * process. owes.py counts what the protocols require and found nothing missing; these are
 * declared on Apple's counterpart CLASSES -- AGXA11FamilyDevice and IOGPUMetalDevice -- which our
 * device does not descend from, so nothing in the chain answers them and no protocol says so.
 * tools/metal/owesclass.py counts that other list: 343 such selectors, 72 of which something in
 * this image actually sends, and NONE of the 72 behind a -respondsToSelector:. QuartzCore does not
 * ask, it sends. So every one of them is terminate(), not a composite that merely looks wrong --
 * which is what setProtectionOptions: did to the window server and what the first of these just
 * did to mediaserverd.
 *
 * A texture LAYOUT answers bytes-per-row, image stride, size and alignment for a descriptor
 * without allocating anything, so CoreAnimation can size an IOSurface before it has a texture.
 * nil is the honest answer rather than a measured one: CA::Render::new_mtl_texture_layout hands
 * our result straight back to its own caller, and that caller is in no other image of this cache,
 * so whether a nil is tolerated is unknown. If the log says it is not, the next step is a small
 * object over the arithmetic -newTextureWithDescriptor: below already does.
 */
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor
			isHeapOrBufferBacked:(BOOL)backed
{
	(void)descriptor;
	(void)backed;
	RW_ONCE("aliothmetal: a texture layout was asked for and this driver has none to give; "
		"CoreAnimation sizes a surface with it before any texture exists, and nil is the "
		"answer until a boot says nil is not tolerated\n");
	return nil;
}

/*
 * A resource group names resources whose cache lines the GPU may drop at the end of a pass -- an
 * AGX cache-management optimisation this port has no control over. nil here is not a guess: the
 * caller tests it (cbz x0 in CA::OGL::MetalContext::mark_cache_drop_hints) and composites without
 * it, and a nil also leaves the counter at zero, which makes -encodeCacheHintTag:... and
 * -encodeCacheHintFinalize:... unreachable. One nil answers three selectors, which is the right
 * shape: refuse where the decision is made rather than at each leaf.
 */
- (id)newResourceGroupFromResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources;
	(void)count;
	return nil;
}

/*
 * Overriding this keeps _MTLDevice's own body from running on our device, and that body is what
 * sends -copyIOSurfaceSharedTextureProperties: and -sparseSurfaceDefaultValue, neither of which
 * we answer. So one override closes three. It agrees with -newSharedTextureHandle below, which
 * answers nil for the same reason: nothing here is shared between processes.
 */
- (id)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	(void)descriptor;
	return nil;
}

/*
 * A texture over memory the CALLER allocated, which CoreAnimation's update_texture stores and
 * uses (docs/metal.md 10.48, selector 5 of the class-declared list). It is answered by name
 * rather than left unrecognized, because an unrecognized selector is terminate() and a named nil
 * is a line in the log -- mediaserverd died 43 times on the one above this before it was
 * answered at all.
 *
 * nil and not a texture, because the contract has no call for it. rwa_texture_from_surface takes
 * an IOSurface, which the kernel hands over as a buffer (kHakiosSurface); a bare pointer into
 * the caller's address space is a different import, and a texture made by copying instead would
 * be wrong in a way nothing would report: the caller writes to its own pages and expects the
 * texture to change.
 */
- (id)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length
		     descriptor:(MTLTextureDescriptor *)descriptor
		    deallocator:(void (^)(void *, NSUInteger))deallocator
{
	HM_SCOPE(HM_TEXTURE);
	/*
	 * (12-09, W9 A3.2) metal_nocopy=1: a MIRROR (see AliothMirror) -- an ordinary texture filled from the caller's pages
	 * before every command buffer that uses it and written back into them after one that may write it, so the caller's
	 * writes are followed after all. The call names no row length, so the rows are taken as packed (width times the
	 * texel) -- an assumption, not checked against its one caller seen, CoreAnimation's update_texture (QuartzCore
	 * 0x18847b1a0, the length rounded up to whole pages).
	 */
	if (alioth_nocopy_on()) {
		RW_ONCE("metal_nocopy=1: -newTextureWithBytesNoCopy: takes the caller's rows as packed (no row length is named)\n");
		return alioth_mirror_texture(self, descriptor, bytes, length, 0,
		    [descriptor width] * alioth_texel_bytes([descriptor pixelFormat]), nil, deallocator);
	}
	(void)bytes;
	(void)length;
	(void)descriptor;
	(void)deallocator;
	RW_ONCE("aliothmetal: a texture over the caller's own memory was asked for, and the "
		"contract has no import for a bare pointer -- only for an IOSurface. Copying "
		"instead would be worse than nil: the caller writes to its pages and expects the "
		"texture to follow (metal_nocopy=1 serves it as a mirror)\n");
	return nil;
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	HM_SCOPE(HM_TEXTURE);
	char why[256] = { 0 };

	if (_mesa == NULL) {
		rw_print("a texture needs the compiler library\n");
		return nil;
	}
	struct rwa_texture_shape shape = {
		.pixel_format = (unsigned)[descriptor pixelFormat],
		.type = (unsigned)[descriptor textureType],
		.width = (unsigned)[descriptor width],
		.height = (unsigned)[descriptor height],
		.depth = (unsigned)[descriptor depth],
		.array_length = (unsigned)[descriptor arrayLength],
		.mip_levels = (unsigned)[descriptor mipmapLevelCount],
		.sample_count = (unsigned)[descriptor sampleCount],
		.usage = (unsigned)[descriptor usage],
	};
	/*
	 * (2026-12-07, R-9 G3) MTLPixelFormatYCBCR8_420_2P with metal_ycbcr=1 or ca_metal=1: on this device a texture of
	 * format 500 holds RGB (the IOSurface import's RGBA8 copy, -aliothYCbCrTextureFor:...), so a plain one is RGBA8 too
	 * and answers 500 -- what CoreAnimation's update_surface makes for an image it wants mipmapped, copies the imported
	 * texture into (-copyFromTexture:...) and gives mipmaps (-generateMipmapsForTexture:). Off, refused as before.
	 */
	BOOL ycbcr = shape.pixel_format == ALIOTH_YCBCR8_420_2P && alioth_ycbcr_on();

	if (ycbcr) {
		shape.pixel_format = MTLPixelFormatRGBA8Unorm;
	}
	/*
	 * (the K40's, 11-16) MTLStorageModeMemoryless: a texture whose contents live only in the GPU's tile memory during a
	 * pass (Metal allows it only as an attachment that is not loaded or stored). Its memory is made at its first real
	 * use (-mesaTexture), not here: a multisample attachment resolved in the tiles (alioth_tile_resolve_fits) is never
	 * used at all -- Flutter's Impeller makes its 4x targets memoryless on an Apple-family device, ~44 MB for a
	 * full-screen BGRA8 one. One with a swizzle is made at once (rare). Boot-arg metal_lazy_memoryless=0: at once.
	 */
	BOOL lazy = [descriptor storageMode] == MTLStorageModeMemoryless && alioth_lazy_memoryless() &&
	    alioth_swizzle_is_identity([descriptor swizzle]);
	uint64_t made_at = mach_absolute_time();
	struct rwa_texture *texture = lazy ? NULL : mesa.texture_create(_mesa, &shape, why, sizeof(why));

	if (texture == NULL && !lazy) {
		rw_print("%s\n", why);
		return nil;
	}
	/* (2026-12-22, issue #11; the default since 12-23) its memory set to zero before anyone sees it
	 * (alioth_zero_new) */
	BOOL zeroed = NO;

	if (!lazy && alioth_zero_new() && mesa.texture_zero != NULL) {
		if (mesa.texture_zero(texture, why, sizeof(why)) != 0) {
			RW_AGAIN("metal_zero_new: a new texture was not set to zero: %s\n", why);
		} else {
			zeroed = YES;
		}
	}
	/* (2026-12-23) metal_ubwc_clear=1: its UBWC flags cleared now, where the whole of it was not
	 * (alioth_ubwc_clear_on) */
	if (!lazy && !zeroed && alioth_ubwc_clear_on() && mesa.texture_ubwc_clear != NULL &&
	    mesa.texture_ubwc_clear(texture, why, sizeof(why)) != 0) {
		RW_AGAIN("metal_ubwc_clear=1: a new texture's UBWC flags were not cleared: %s\n", why);
	}
	if (!lazy) {
		/* (2026-12-13, S2.4) for ca_frames=1's long-frame line: the texture, its bytes as a packed one, the time */
		alioth_frame_count(FC_TEXTURES, 1);
		alioth_frame_count(FC_TEXTURE_BYTES, (uint64_t)alioth_texel_bytes(shape.pixel_format) * shape.width *
		    MAX(shape.height, 1u) * MAX(shape.depth, 1u) * MAX(shape.array_length, 1u) * MAX(shape.sample_count, 1u));
		alioth_frame_count(FC_TEXTURE_T, mach_absolute_time() - made_at);
	}
	AliothMetalTexture *made = [[AliothMetalTexture alloc] initWithAliothDevice:self texture:texture shape:&shape];

	if (made != nil && lazy) {
		[made aliothSetLazy];
		__atomic_fetch_add(&alioth_memoryless_counts[0], 1, __ATOMIC_RELAXED);
		alioth_census_made(made, descriptor, YES);      /* (S2.1, metal_stats=1) */
		return made;
	}
	[made aliothAccount];   /* (2026-12-10, W10 P7.1: the device's currentAllocatedSize) */

	/* (the K40's) MTLTextureDescriptor.swizzle: what sampling it reads (nil when that cannot be done: a
	 * texture whose channels came back in another order would be found much later, by a picture) */
	if (made != nil && ![made aliothSetSwizzle:[descriptor swizzle]]) {
		[made release];
		return nil;
	}
	if (made != nil && ycbcr) {
		[made aliothSetAskedFormat:ALIOTH_YCBCR8_420_2P];
	}
	alioth_census_made(made, descriptor, NO);       /* (S2.1, metal_stats=1: the swizzle set, so it is said) */
	return made;
}

- (id)aliothTileProxyLike:(id)texture
{
	NSUInteger format = [texture pixelFormat], w = [texture width], h = [texture height];
	NSString *key = [NSString stringWithFormat:@"%lu %lux%lu", (unsigned long)format, (unsigned long)w, (unsigned long)h];
	id proxy;

	@synchronized (self) {
		if (_tileProxies == nil) {
			_tileProxies = [[NSMutableDictionary alloc] init];
		}
		if ((proxy = [_tileProxies objectForKey:key]) == nil && [_tileProxies count] < 8) {
			MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h
			    mipmapped:NO];

			d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
			d.storageMode = MTLStorageModePrivate;
			if ((proxy = [self newTextureWithDescriptor:d]) != nil) {
				[_tileProxies setObject:proxy forKey:key];
				[proxy release];
				rw_print("a multisample pass into an IOSurface resolves in the tiles into a texture of the driver's own "
				         "(%s), copied into the surface by a blit\n", [key UTF8String]);
			}
		}
	}
	return proxy;
}

/* The sampler's own base class exists and owes its protocol nothing, so this is the cheapest
 * object in the driver: the state goes to the compiler library, which maps it the same way it
 * maps a shader's own `constexpr sampler` word -- one vocabulary, so the two can be checked
 * against each other (docs/air.md 3.3). */
- (id)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor
{
	char why[256] = { 0 };

	if (_mesa == NULL) {
		rw_print("a sampler needs the compiler library\n");
		return nil;
	}
	struct rwa_sampler_state state = {
		.address = { (unsigned)[descriptor sAddressMode],
			     (unsigned)[descriptor tAddressMode],
			     (unsigned)[descriptor rAddressMode] },
		.min_filter = (unsigned)[descriptor minFilter],
		.mag_filter = (unsigned)[descriptor magFilter],
		.mip_filter = (unsigned)[descriptor mipFilter],
		.compare_function = (unsigned)[descriptor compareFunction],
		.max_anisotropy = (unsigned)[descriptor maxAnisotropy],
		.normalized_coordinates = [descriptor normalizedCoordinates] ? 1 : 0,
		.lod_min = [descriptor lodMinClamp],
		.lod_max = [descriptor lodMaxClamp],
	};
	struct rwa_sampler *sampler = mesa.sampler_create(_mesa, &state, why, sizeof(why));

	if (sampler == NULL) {
		rw_print("%s\n", why);
		return nil;
	}
	return [[AliothMetalSampler alloc] initWithAliothDevice:self
							 sampler:sampler
						      descriptor:descriptor];
}

/*
 * The depth/stencil state, which _MTLDevice does not implement at all: unlike -compiler,
 * whose body is `mov x0, #0; ret`, this selector is simply absent from the base class's
 * method list, so the whole of it is a driver's. (Apple's own is AGXA11FamilyDepthStencilState
 * over the same _MTLDepthStencilState this one inherits.)
 *
 * MTLDepthStencilDescriptor is read here, in Metal's words, and translated by the compiler
 * library -- which is where the two enumerations that do NOT line up are turned over:
 * MTLStencilOperationInvert is 5 and Gallium's INVERT is 7, so a cast would turn "invert the
 * stencil" into "increment it and wrap", and that is a different picture rather than a
 * failure. This side only reads properties and names them.
 */
- (id)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor
{
	char why[256] = { 0 };

	if (descriptor == nil) {
		rw_print("a depth/stencil state needs a descriptor\n");
		return nil;
	}
	if (_mesa == NULL) {
		rw_print("a depth/stencil state needs the compiler library\n");
		return nil;
	}
	if (mesa.depth_stencil_create == NULL) {
		rw_print("this compiler library has no depth/stencil state, so it "
		         "is older than this driver and cannot test depth\n");
		return nil;
	}

	/* frontFaceStencil and backFaceStencil are null_resettable: the setter takes nil
	 * and the getter hands back Metal's default descriptor, so both are read without a
	 * nil check -- and when one is nil anyway, the zeroed face left behind is compare
	 * Always with every operation Keep, which is that same default. */
	MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil],
					   [descriptor backFaceStencil] };
	struct rwa_depth_stencil_state state = {
		.depth_compare_function = (unsigned)[descriptor depthCompareFunction],
		.depth_write_enabled = [descriptor isDepthWriteEnabled] ? 1 : 0,
	};
	struct rwa_stencil_face *out[2] = { &state.front, &state.back };

	for (unsigned i = 0; i < 2; i++) {
		if (faces[i] == nil) {
			*out[i] = (struct rwa_stencil_face){
				.compare_function = MTLCompareFunctionAlways,
				.read_mask = 0xffffffff, .write_mask = 0xffffffff,
			};
			continue;
		}
		*out[i] = (struct rwa_stencil_face){
			.compare_function = (unsigned)[faces[i] stencilCompareFunction],
			.stencil_fail_operation = (unsigned)[faces[i] stencilFailureOperation],
			.depth_fail_operation = (unsigned)[faces[i] depthFailureOperation],
			.depth_stencil_pass_operation =
			    (unsigned)[faces[i] depthStencilPassOperation],
			.read_mask = (unsigned)[faces[i] readMask],
			.write_mask = (unsigned)[faces[i] writeMask],
		};
	}

	struct rwa_depth_stencil *made = mesa.depth_stencil_create(_mesa, &state, why,
								   sizeof(why));

	if (made == NULL) {
		rw_print("%s\n", why);
		return nil;
	}
	return [[AliothMetalDepthStencilState alloc] initWithAliothDevice:self
								     state:made
								descriptor:descriptor];
}

/* _MTLDevice's own newCommandQueue and newCommandQueueWithMaxCommandBufferCount: are real
 * and both end here, where its body is `mov x0, #0; ret` (0x181aac688) -- a refusal that
 * announces itself as nothing at all. */
/*
 * -[MTLDevice newArgumentEncoderWithArguments:], the path an application takes when it
 * describes the set itself instead of taking it from a shader.
 *
 * Everything this encoder needs is in the descriptors -- how many members, which kind
 * each is, and therefore the length and the alignment -- and that is the whole of the
 * layout, because the records are keyed by Metal's `[[id(n)]]` and the FLAT index each
 * member is bound at comes from the pipeline's own shader at the draw. So an encoder made
 * this way records exactly as one made from a module does.
 *
 * Three shapes are refused BY NAME rather than encoded into something, each because the
 * frontend refuses the matching shader when it translates it (docs/air.md 8.2.1), so a
 * record of ours could never be asked for:
 *
 *   - a member that is not a pointer, a texture or a sampler: a VALUE inside the set,
 *     which this frontend binds nothing for;
 *   - an array of descriptors (arrayLength above 1), which no module in reach declares
 *     and which a shader could index at run time;
 *   - indices with a gap in them. Metal's own encodedLength is over the highest index, so
 *     a set declaring [[id(0)]] and [[id(5)]] is 48 bytes and not 16 -- and this library
 *     answers 8 bytes per member. Saying so is better than handing back a length the
 *     application would allocate too little memory from.
 */
- (id)newArgumentEncoderWithArguments:(NSArray *)arguments
{
	struct rwa_argbuf_layout layout = { 0 };
	NSUInteger count = [arguments count];

	if (mesa.argbuf_encode_buffer == NULL || mesa.module_argbufs == NULL) {
		rw_print("this compiler library has no argument buffers in it, so "
		         "an encoder would record what no draw could read\n");
		return nil;
	}
	if (count == 0 || count > RWA_MAX_ARGBUF_MEMBERS) {
		rw_print("an argument encoder of %lu members: this driver records "
		         "1 to %u\n", (unsigned long)count, RWA_MAX_ARGBUF_MEMBERS);
		return nil;
	}
	layout.metal_index = ~0u;      /* the application binds it where it likes */
	layout.alignment = 8;
	layout.member_count = (unsigned)count;
	layout.encoded_length = 8 * (unsigned)count;

	uint64_t seen = 0;
	for (NSUInteger i = 0; i < count; i++) {
		MTLArgumentDescriptor *d = [arguments objectAtIndex:i];
		NSUInteger index = [d index];
		NSUInteger type = [d dataType];
		NSUInteger array = [d arrayLength];
		unsigned kind;

		switch (type) {
		case MTLDataTypePointer: kind = RWA_ARGBUF_BUFFER; break;
		case MTLDataTypeTexture: kind = RWA_ARGBUF_TEXTURE; break;
		case MTLDataTypeSampler: kind = RWA_ARGBUF_SAMPLER; break;
		default:
			rw_print("member %lu of this argument encoder is "
			         "MTLDataType %lu, and this port binds a buffer, a texture or a "
			         "sampler member: a value inside a set is refused when the "
			         "shader is translated\n", (unsigned long)index,
			         (unsigned long)type);
			return nil;
		}
		if (array > 1) {
			rw_print("member %lu of this argument encoder is an array "
			         "of %lu descriptors, and this port's frontend refuses a member "
			         "spanning more than one descriptor index\n",
			         (unsigned long)index, (unsigned long)array);
			return nil;
		}
		if (index >= count || (seen & (1ull << index)) != 0) {
			rw_print("this argument encoder has %lu members and one of "
			         "them is index %lu: Metal's encodedLength is over the highest "
			         "index, so this driver will not answer a length for indices "
			         "with a gap or a repeat in them\n", (unsigned long)count,
			         (unsigned long)index);
			return nil;
		}
		seen |= 1ull << index;
		layout.members[i].id = (unsigned)index;
		layout.members[i].kind = kind;
		/* The flat index is the SHADER's to allocate, and there is no shader here:
		 * the draw takes it from the pipeline's own resource list, where the member
		 * is named by (set, id) exactly as the application named it. */
		layout.members[i].index = ~0u;
	}
	return [[AliothMetalArgumentEncoder alloc] initWithAliothDevice:self layout:&layout
							      fromModule:NO];
}

/* The iOS 16 form, which takes a reflection object (MTLBufferBinding) instead of
 * descriptors. Declined by name: every reflection object in this process comes from
 * Metal's own compiler, which is nil here (docs/metal.md 10.7), so an application that
 * has one did not get it from us and this driver has nothing to read out of it. */
- (id)newArgumentEncoderWithBufferBinding:(id)binding
{
	(void)binding;
	rw_print("-newArgumentEncoderWithBufferBinding: takes a reflection "
	         "object, and reflection on this port needs Metal's own compiler, which is "
	         "nil; ask a function for an encoder (-newArgumentEncoderWithBufferIndex:) or "
	         "describe the set with MTLArgumentDescriptors\n");
	return nil;
}

/*
 * And the function path, which the method installed into Metal's own _MTLFunction
 * forwards here.
 * The layout is read out of the function's bitcode -- the one thing this port has that
 * Metal's reflection has not -- so the numbers are the module's own.
 */
- (id)aliothArgumentEncoderForFunction:(id)function bufferIndex:(NSUInteger)index
{
	static SEL bitcode;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	if (_mesa == NULL || mesa.module_argbufs == NULL) {
		rw_print("no compiler library, so the argument buffer layout of "
		         "this function cannot be read\n");
		return nil;
	}
	if (function == nil || ![function respondsToSelector:bitcode]) {
		rw_print("this function does not answer bitcodeData, so its "
		         "argument buffers cannot be read\n");
		return nil;
	}
	NSData *air = ((NSData *(*)(id, SEL))objc_msgSend)(function, bitcode);

	if (air == nil || [air length] == 0) {
		rw_print("this function has no bitcode\n");
		return nil;
	}

	char why[512] = { 0 };
	struct rwa_argbuf_layout sets[8];
	unsigned count = 0;

	if (mesa.module_argbufs(_mesa, [air bytes], [air length],
				[[function name] UTF8String], sets,
				(unsigned)(sizeof(sets) / sizeof(sets[0])), &count, why,
				sizeof(why)) != 0) {
		/* the frontend's own sentence, passed through: it names what it refused */
		rw_print("%s\n", why);
		return nil;
	}
	for (unsigned i = 0; i < count; i++) {
		if (sets[i].metal_index != (unsigned)index) {
			continue;
		}
		return [[AliothMetalArgumentEncoder alloc] initWithAliothDevice:self
									  layout:&sets[i]
								      fromModule:YES];
	}
	/* Metal's own words for this, and its own reason: there is no argument buffer at
	 * that index. Ours says which indices there ARE, because an application that asked
	 * for the wrong one has no other way to find out. */
	char which[96] = "";

	for (unsigned i = 0; i < count; i++) {
		char one[16];

		snprintf(one, sizeof(one), "%s%u", i ? ", " : " at ", sets[i].metal_index);
		strlcat(which, one, sizeof(which));
	}
	rw_print("bufferIndex %lu does not identify an argument buffer: this function "
	         "declares %u%s\n", (unsigned long)index, count, which);
	return nil;
}

- (id)newCommandQueueWithDescriptor:(id)descriptor
{
	/* Apple's own -newCommandQueue and -newCommandQueueWithMaxCommandBufferCount: build a
	 * descriptor and end here, so one usually arrives; when this is called directly with
	 * nil, one is made, because the base class validates it and refuses nil. */
	id use = descriptor != nil ? [[descriptor retain] autorelease] :
	    [[[MTLCommandQueueDescriptor alloc] init] autorelease];

	return [[AliothMetalCommandQueue alloc] initWithAliothDevice:self descriptor:use];
}

/*
 * Where subsystem (1) is finally asked to do its work.
 *
 * Both pipeline entry points of _MTLDevice route through -[_MTLDevice compiler], which is
 * `mov x0, #0; ret`, so a driver that leaves them alone gets nil and no error -- which is
 * exactly what this device did before this method existed. Overriding them, as AGX does, is
 * what keeps us out of Apple's compiler: the AIR comes from the function object and goes to
 * our own front end.
 *
 * The cost of that road, named in docs/metal.md 10.7, was that -newFunctionWithName:constantValues:
 * and -[MTLFunction reflectionWithOptions:] returned nil. (The K40's, corrected 11-16: function
 * constants work -- System Check's metal.constants, 11-09 -- and reflection is built from the
 * AIR's metadata, rwa_render_arguments.)
 */
- (id)newComputePipelineStateWithDescriptor:(id)descriptor
				    options:(NSUInteger)options
				 reflection:(id *)reflection
				      error:(NSError **)error
{
	(void)options;
	id state = [self pipelineForFunction:[descriptor computeFunction] descriptor:descriptor error:error];

	/* (the K40's) Metal's reflection of it, which was nil: AliothMetalArgument */
	if (reflection != NULL) {
		*reflection = state != nil ? [state aliothReflection] : nil;
	}
	return state;
}

- (id)newComputePipelineStateWithFunction:(id)function
				  options:(NSUInteger)options
			       reflection:(id *)reflection
				    error:(NSError **)error
{
	(void)options;
	id state = [self newComputePipelineStateWithFunction:function error:error];

	if (reflection != NULL) {
		*reflection = state != nil ? [state aliothReflection] : nil;
	}
	return state;
}

- (id)newComputePipelineStateWithDescriptor:(id)descriptor error:(NSError **)error
{
	return [self pipelineForFunction:[descriptor computeFunction] descriptor:descriptor
				  error:error];
}

/* _MTLDevice's own version of this builds an MTLComputePipelineDescriptorInternal and
 * re-sends to self, so overriding it is not strictly needed -- but a descriptor is what the
 * pipeline state's base class demands, and making one here keeps the three entry points
 * reaching the same code with the same arguments. */
/* The same hole on the compute side, and the same reason. */
- (void)newComputePipelineStateWithFunction:(id)function
			  completionHandler:(void (^)(id, NSError *))handler
{
	NSError *error = nil;
	id state = [self newComputePipelineStateWithFunction:function error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newComputePipelineStateWithDescriptor:(id)descriptor
				      options:(NSUInteger)options
			    completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;
	id reflection = nil;
	id state = [self newComputePipelineStateWithDescriptor:descriptor
						      options:options
						   reflection:&reflection
							error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

/* (the K40's) and the function form of it, which Metal's own sends to the nil compiler as well */
- (void)newComputePipelineStateWithFunction:(id)function
				    options:(NSUInteger)options
			  completionHandler:(void (^)(id, id, NSError *))handler
{
	NSError *error = nil;
	id reflection = nil;
	id state = [self newComputePipelineStateWithFunction:function options:options reflection:&reflection
						       error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

- (id)newComputePipelineStateWithFunction:(id)function error:(NSError **)error
{
	Class internal = objc_getClass("MTLComputePipelineDescriptorInternal");
	id descriptor = internal != Nil ? [[internal alloc] init] :
	    (id)[[MTLComputePipelineDescriptor alloc] init];

	if (descriptor == nil) {
		return [self fail:error with:@"no pipeline descriptor class to build one from"];
	}
	[descriptor setComputeFunction:function];
	id state = [self pipelineForFunction:function descriptor:descriptor error:error];

	[descriptor release];
	return state;
}

/* One place where a function becomes a pipeline, so that the three entry points above
 * cannot drift apart. */
- (id)pipelineForFunction:(id)function descriptor:(id)descriptor error:(NSError **)error
{
	HM_SCOPE(HM_COMPUTE);
	static SEL bitcode;

	if (bitcode == NULL) {
		bitcode = sel_getUid("bitcodeData");
	}
	if (function == nil) {
		return [self fail:error with:@"the descriptor has no compute function"];
	}
	if (_mesa == NULL) {
		return [self fail:error with:@"there is no GPU compiler here: either the Adreno "
					     @"was not started (gpu=1) or libhakios.air.dylib "
					     @"is missing"];
	}
	/* (2026-12-10, W10 P7.1) linked functions: counted; refused only with metal_strict=1 */
	if (alioth_linked_functions(self, _cmd, descriptor)) {
		return [self fail:error with:@"metal_strict=1: this pipeline links functions (function pointers, function "
					     @"tables, dynamic libraries), which this driver does not implement"];
	}
	if (![function respondsToSelector:bitcode]) {
		return [self fail:error with:@"this function does not answer bitcodeData, so its "
					     @"AIR cannot be read"];
	}
	NSData *air = ((NSData *(*)(id, SEL))objc_msgSend)(function, bitcode);

	if (air == nil || [air length] == 0) {
		return [self fail:error with:@"the function has no bitcode"];
	}

	char why[512] = { 0 };
	struct rwa_compute_info info = { 0 };
	uint64_t made = mach_absolute_time();
	/* (2026-12-14, S2.5) metal_fnconst_fold=1: a fold's kernel with its constants (rwa_compute_create_fc), and from
	 * Metal's own specialisation when the library refuses it with them (as the render pipelines above) */
	struct rwa_stage_constants fc;
	BOOL fold = alioth_folded(function, &fc, &air);
	struct rwa_compute *compute = NULL;

	if (fold && mesa.compute_create_fc == NULL) {
		air = alioth_fold_refused(function, "this compiler library has no rwa_compute_create_fc");
		fold = NO;
	}
	if (fold) {
		compute = mesa.compute_create_fc(_mesa, [air bytes], [air length], [[function name] UTF8String], &fc, &info,
		    why, sizeof(why));
		if (compute == NULL && fc.refused) {
			air = alioth_fold_refused(function, why);
			fold = NO;
		}
	}
	if (compute == NULL && !fold && air != nil) {
		compute = mesa.compute_create(_mesa, [air bytes], [air length],
					      [[function name] UTF8String], &info,
					      why, sizeof(why));
	} else if (compute == NULL && air == nil && why[0] == '\0') {
		snprintf(why, sizeof(why), "a folded function's own specialisation by Metal failed");
	}
	if (compute != NULL && fold) {
		__atomic_fetch_add(&alioth_fold_counts[FF_PIPELINES], 1, __ATOMIC_RELAXED);
	}

	alioth_stat(ST_PIPELINE, made);
	if (compute == NULL) {
		/* The front end's own sentence, passed through rather than replaced: it says
		 * which construct it refused, and an application can act on that. */
		return [self fail:error with:[NSString stringWithUTF8String:why]];
	}
	AliothMetalComputePipeline *pipeline = [[AliothMetalComputePipeline alloc] initWithAliothDevice:self
												compute:compute
												   info:&info
											     descriptor:descriptor];

	/* (2026-12-23, metal_draw_trace=N) its kernel's name and hash, for its dispatches' lines: only while the
	 * trace is on */
	if (pipeline != nil && alioth_trace_mode != TRACE_OFF) {
		struct alioth_trace_pipe *p = hm_calloc(7473, 1, sizeof(*p));

		if (p != NULL) {
			alioth_trace_stage(p->stage[0], sizeof(p->stage[0]), function, air);
			snprintf(p->stage[1], sizeof(p->stage[1]), "none");
		}
		[pipeline aliothTraceKeep:p];
	}
	return pipeline;
}

- (id)fail:(NSError **)error with:(NSString *)reason
{
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"AliothMetal" code:1
					 userInfo:@{ NSLocalizedDescriptionKey: reason }];
	}
	return nil;
}

/*
 * The rest of what MTLDevice and MTLDeviceSPI require.
 *
 * Measured on the phone: 44 of the methods those two protocols require are answered by
 * nothing in the _MTLDevice chain (docs/metal.md 10.8). Until they are answered, any
 * application that asks one gets "unrecognized selector" and dies -- and that matters more
 * than it looks, because the gates inside Metal are assertions, so a process that asks a
 * question this device cannot answer does not degrade, it aborts, and launchd restarts it.
 *
 * So each of these answers, and each answers HONESTLY: a capability we have not got is
 * declined rather than claimed, a quantity we do not track says so in its comment rather
 * than inventing a number that something would then rely on. Where a number is a placeholder
 * it is marked as one; where the right authority is the compiler library rather than this
 * file, that is written down, because the next person to touch it will want to know.
 */

- (uint64_t)registryID
{
	/* Not invented: the registry's own identifier for the service Metal handed us. */
	uint64_t id = 0;

	if (_acceleratorService != IO_OBJECT_NULL &&
	    IORegistryEntryGetRegistryEntryID(_acceleratorService, &id) == KERN_SUCCESS) {
		return id;
	}
	return 0;
}

/* The a635 runs up to 1024 threads in a threadgroup, which is also what every pipeline the
 * compiler library has compiled reports back (10.15). The per-dimension limits are Metal's
 * usual shape for that; the authority should become the library itself once the contract has
 * a call for it. */
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 64); }

/* The number _MTLDevice's own limits table was filled with for this feature profile. Also a
 * placeholder in the same sense: the hardware's figure belongs to Mesa, not here. */
- (NSUInteger)maxThreadgroupMemoryLength { return 16384; }

- (BOOL)hasUnifiedMemory { return YES; }   /* one memory on this SoC, shared with the CPU */

/* Nothing here tracks allocation yet, and two of these are read by applications deciding how
 * much to allocate, so they answer a figure that is plausible for this phone rather than 0,
 * which would read as "allocate nothing". That they are not measured is the point of this
 * comment. */
/*
 * (2026-12-10, W10 P7.1) HONEST CAPS, memory. metal_honest_caps=1:
 *   - currentAllocatedSize: what this process's buffers and textures hold now (alioth_allocated: buffers' lengths,
 *     textures' estimates) -- where 0 said "nothing" whatever was allocated;
 *   - recommendedMaxWorkingSetSize: the GPU's address space, 0xe0000000 bytes (3.5 GiB: hakios.adreno.c's
 *     GPU_ADDRESSES_SIZE, from 0x20000000 to 4 GB, the one range every buffer of every process is given its GPU
 *     address from), or the phone's memory if that is less. It is the hard ceiling and it is shared: what the other
 *     processes hold (backboardd's surfaces) is not visible from here, so an application gets less than that.
 * Off: the placeholders above, as before.
 */
- (uint64_t)recommendedMaxWorkingSetSize
{
	if (alioth_honest_caps()) {
		uint64_t memory = 0;
		size_t len = sizeof(memory);

		if (sysctlbyname("hw.memsize", &memory, &len, NULL, 0) != 0 || memory == 0) {
			memory = UINT64_MAX;
		}
		return MIN(0xe0000000ULL, memory);
	}
	return 512ULL << 20;
}
- (uint64_t)currentAllocatedSize
{
	return alioth_honest_caps() ? __atomic_load_n(&alioth_allocated[0], __ATOMIC_RELAXED) +
	    __atomic_load_n(&alioth_allocated[1], __ATOMIC_RELAXED) : 0;
}
- (uint64_t)sharedMemorySize             { return 512ULL << 20; }
- (uint64_t)dedicatedMemorySize          { return 0; }   /* none: the memory is shared */
- (uint64_t)maxBufferLengthInternal      { return 256ULL << 20; }

- (BOOL)isLowPower      { return NO; }
- (BOOL)isHeadless      { return NO; }
- (BOOL)isRemovable     { return NO; }
- (BOOL)supportPriorityBand { return NO; }

/* Declined rather than claimed: no sparse textures, and a yes here would be acted on.
 *
 * Depth24Unorm_Stencil8 stays NO now that there IS a depth path, and it is not a leftover:
 * Metal's own header marks that format API_UNAVAILABLE(ios), the compiler library refuses it
 * by name for the same reason, and iOS depth is Depth16Unorm, Depth32Float or
 * Depth32Float_Stencil8 -- which this device does answer for. A yes here would offer a
 * format no texture could be made of. */
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }

/*
 * (2026-12-06, R-9 G5) Three answers CoreAnimation's new_metal_context reads, given here and no longer left to Apple's
 * tables. _MTLDevice's getters forward to its _MTLDeviceFeatureQueries (+0x160), whose answers follow the families the
 * feature profile pushed -- so a metal_profile= or one family more would move them without anybody deciding it, and
 * each decides a road of the compositor. Each is the answer Apple's table gives today at profile 1 (R-9 section 3), so
 * nothing a working application sees changes:
 *   - tile shaders NO (= supportsFamily:Apple4, NO): the tile entry points of AliothMetalRenderEncoder are stubs and
 *     the Adreno has no imageblocks; CA's get_tile_pipeline / tile_downsample_surface are taken only on YES;
 *   - extended XR10 formats NO (= Apple3, NO): alioth_drawable.m's IOSurface table refuses the XR family, whose
 *     IOSurfaces the kernel makes 'BGRA'; CA's offscreen surfaces stay BGRA8;
 *   - memoryless render targets YES (= Apple1, YES): a memoryless texture is made without memory and given it at a
 *     first real use (-newTextureWithDescriptor:, metal_lazy_memoryless). CA's add_memoryless_textures has not been
 *     tried on it, so boot-arg metal_memoryless=0 answers NO (a kill switch; CA_ENABLE_MEMORYLESS is CA's own).
 * The others it reads (FP16, raster order groups, SIMD-group, YCbCr 12-bit) are still Apple's: their values are to be
 * read on the phone first (R-9 S1), and answering one differently would change what applications see.
 */
- (BOOL)supportsTileShaders         { return NO; }
- (BOOL)supportsExtendedXR10Formats { return NO; }

static BOOL
alioth_memoryless_targets(void)
{
	static dispatch_once_t once;
	static BOOL yes = YES;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "metal_memoryless=0") != NULL) {
			yes = NO;
			rw_print("metal_memoryless=0: -supportsMemorylessRenderTargets answers NO\n");
		}
	});
	return yes;
}

- (BOOL)supportsMemorylessRenderTargets { return alioth_memoryless_targets(); }

static BOOL alioth_ca_metal_armed;      /* (a tentative definition: the variable is ca_metal=1's, further down) */

/*
 * (2026-12-07, R-9 follow-up) Three more answers new_metal_context reads, given here ONLY in the process where ca_metal=1
 * registered this device (backboardd; alioth_ca_metal_armed) -- everywhere else Apple's table answers as before, so no
 * application sees a change:
 *   - iosurfaceReadOnlyTextureAlignmentBytes 64: CA hands it to CADeviceSetMinimumAlignment, which is the row alignment
 *     is_viable_texture_from_iosurface demands before it imports a surface, the one CA gives the IOSurfaces it makes, and
 *     the one CA::Context::connect_remote passes on to every client's backing store. Freedreno lays a linear texture
 *     over rows of a multiple of 64 bytes and no other (alioth_drawable.m refuses the rest), so a surface CA judges
 *     viable at a smaller alignment would be its "Failed to allocate MTLTexture from IOSurface" and an empty layer.
 *   - deviceLinearReadOnlyTextureAlignmentBytes: an alignment no address meets. copy_image_to_texture tries
 *     -newBufferWithBytesNoCopy: + -newLinearTextureWithDescriptor: over an image's own memory when the memory is
 *     aligned to it; both answer nil on this device (the kernel maps no caller's pages, and no texture is laid over a
 *     buffer), and CA then logs "nil buffer from memory" for that image every time and takes its copying road. Told
 *     this, it takes that road at once.
 *   - supportsRasterOrderGroups NO: MetalLimits bit 0x1000 for the compositor's shaders. Apple's answer at profile 1 is
 *     NO already (Apple4 and up); a metal_profile= of 5 or more would make it YES, and nothing here orders fragments.
 */
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes
{
	return alioth_ca_metal_armed ? 64 : [super iosurfaceReadOnlyTextureAlignmentBytes];
}
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes
{
	return alioth_ca_metal_armed ? ((NSUInteger)1 << 48) : [super deviceLinearReadOnlyTextureAlignmentBytes];
}
- (BOOL)supportsRasterOrderGroups
{
	return alioth_ca_metal_armed || alioth_honest_caps() ? NO : [super supportsRasterOrderGroups];
}

/*
 * (2026-12-10, W10 P7.1) HONEST CAPS, features. With metal_honest_caps=1 each of these answers NO (or nothing) because
 * this driver refuses the feature -- alioth_refused counts every call that asks for one anyway -- whatever family
 * metal_profile= claims; off, each is Apple's own (_MTLDevice -> _MTLDeviceFeatureQueries, from the families), which
 * at the default profile 1 should already be NO for all of them (Apple3 and up, Mac2). System Check's metal.caps reads
 * both ways (work/out/w10/metal-caps.md).
 *   - tessellation (no tessellator: patch draws record nothing);
 *   - imageblocks and their sample coverage (no tile pipelines; supportsTileShaders is NO at all times, above);
 *   - raster order groups (the shader is translated, nothing orders its fragments: rwa_refusal_counts' RWA_RC_ROG);
 *   - function pointers and dynamic libraries (linked functions and function tables are refused);
 *   - ray tracing, primitive motion blur (no acceleration structures);
 *   - barycentric coordinates (the frontend does not translate [[barycentric_coord]]);
 *   - BC textures (no BC1-BC7 in the compiler library's pixel format table, though the Adreno samples them);
 *   - counter sets and counter sampling (no counters: sampling writes nothing);
 *   - sparse tiles (no sparse textures: resourceStateCommandEncoder is nil);
 *   - one viewport (the encoder takes the first of several).
 */
- (BOOL)supportsTessellation                  { return alioth_honest_caps() ? NO : [super supportsTessellation]; }
- (BOOL)supportsIndirectTessellation          { return alioth_honest_caps() ? NO : [super supportsIndirectTessellation]; }
- (BOOL)supportsImageBlocks                   { return alioth_honest_caps() ? NO : [super supportsImageBlocks]; }
- (BOOL)supportsImageBlockSampleCoverageControl
{
	return alioth_honest_caps() ? NO : [super supportsImageBlockSampleCoverageControl];
}
- (BOOL)areRasterOrderGroupsSupported
{
	return alioth_ca_metal_armed || alioth_honest_caps() ? NO : [super areRasterOrderGroupsSupported];
}
- (BOOL)supportsFunctionPointers              { return alioth_honest_caps() ? NO : [super supportsFunctionPointers]; }
- (BOOL)supportsFunctionPointersFromRender
{
	return alioth_honest_caps() ? NO : [super supportsFunctionPointersFromRender];
}
- (BOOL)supportsFunctionPointersFromMesh
{
	return alioth_honest_caps() ? NO : [super supportsFunctionPointersFromMesh];
}
- (BOOL)supportsDynamicLibraries              { return alioth_honest_caps() ? NO : [super supportsDynamicLibraries]; }
- (BOOL)supportsRenderDynamicLibraries
{
	return alioth_honest_caps() ? NO : [super supportsRenderDynamicLibraries];
}
- (BOOL)supportsRaytracing                    { return alioth_honest_caps() ? NO : [super supportsRaytracing]; }
- (BOOL)supportsRaytracingFromRender          { return alioth_honest_caps() ? NO : [super supportsRaytracingFromRender]; }
- (BOOL)supportsPrimitiveMotionBlur           { return alioth_honest_caps() ? NO : [super supportsPrimitiveMotionBlur]; }
- (BOOL)supportsShaderBarycentricCoordinates
{
	return alioth_honest_caps() ? NO : [super supportsShaderBarycentricCoordinates];
}
- (BOOL)areBarycentricCoordsSupported         { return alioth_honest_caps() ? NO : [super areBarycentricCoordsSupported]; }
- (BOOL)supportsBCTextureCompression          { return alioth_honest_caps() ? NO : [super supportsBCTextureCompression]; }
- (NSArray *)counterSets                      { return alioth_honest_caps() ? @[] : [super counterSets]; }
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)point
{
	return alioth_honest_caps() ? NO : [super supportsCounterSampling:point];
}
- (NSUInteger)sparseTileSizeInBytes           { return alioth_honest_caps() ? 0 : [super sparseTileSizeInBytes]; }
- (NSUInteger)maxViewportCount                { return alioth_honest_caps() ? 1 : [super maxViewportCount]; }

/*
 * One sample, STILL -- and this one needs its reason written down, because it is now the
 * narrower statement of the two this driver could make.
 *
 * The compiler library does make multisample textures since docs/metal.md 10.34: the
 * Adreno gives 2 and 4 samples, a render pass of that count fills one, and a shader reads
 * one with read(coord, sample). So "count == 1" is no longer what this device CAN do with
 * a multisample texture.
 *
 * It is what this device can do with one for an APPLICATION, and that is what the
 * selector asks. An application that is told four samples makes a four-sample attachment
 * and then asks for its result in a one-sample texture -- MTLStoreActionMultisampleResolve,
 * or MTLRenderPassColorAttachmentDescriptor.resolveTexture -- and this driver has neither:
 * the contract stores what it has and resolves nothing. AppleMetalGLRenderer is exactly
 * such an application (its own six multisample fragment shaders are the ones 10.34 is
 * about), and a GL context given an MSAA config it cannot resolve is worse off than one
 * given none. So the yes waits for the resolve, and the measurement of the texture does
 * not wait for the yes: a test binds one without asking.
 *
 * (The K40, 2026-11-09: the resolve is here -- -endEncoding records it and the GPU does it,
 * rwa_texture_resolve -- so the answer is the Adreno's own, 1, 2 and 4.)
 *
 * Note also that -supportsTextureSampleCount: is not a second answer to keep in step. It
 * is one instruction in _MTLDevice (0x181a17890) that tail-calls -supportsSampleCount:,
 * which _MTLDevice itself does not implement at all -- so this method is the whole of
 * both, and without it that forward would die on an unrecognized selector naming OUR
 * class (docs/metal.md 10.1's trap).
 *
 * (2026-12-23, Yamanote Rush's frame rate -- a test road) boot-arg metal_max_samples=1 or =2: counts above it are
 * answered no, so an application that picks the highest count it is told (Unity's MSAA setting) asks for fewer. A
 * 4x pass of 9 bytes a sample (RG11B10F + D32S8) fills the tiles 60 times at 886x1918; 2x about 30, 1x about 15.
 * Only the answer changes: a texture of more samples asked without the question is still made.
 */
static NSUInteger
alioth_max_samples(void)
{
	static NSUInteger max = 4;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;
		const char *at;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 &&
		    (at = strstr(args, "metal_max_samples=")) != NULL && (at == args || at[-1] == ' ') &&
		    (at[18] == '1' || at[18] == '2')) {
			max = (NSUInteger)(at[18] - '0');
			rw_print("metal_max_samples=%lu: sample counts above %lu are answered unsupported (a test road)\n",
			    (unsigned long)max, (unsigned long)max);
		}
	});
	return max;
}

- (BOOL)supportsSampleCount:(NSUInteger)count
{
	if (count > alioth_max_samples()) {
		return NO;
	}
	return count == 1 || (mesa.texture_resolve != NULL && (count == 2 || count == 4));
}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type
			     pixelFormat:(NSUInteger)format
			     sampleCount:(NSUInteger)samples
{
	(void)type; (void)format; (void)samples;
	return MTLSizeMake(0, 0, 0);
}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type
			     pixelFormat:(NSUInteger)format
			     sampleCount:(NSUInteger)samples
			  sparsePageSize:(NSInteger)page
{
	(void)page;
	return [self sparseTileSizeWithTextureType:type pixelFormat:format sampleCount:samples];
}

/* These are bitfields of floating-point behaviours a device claims. Claiming none is the
 * honest answer while nothing has verified any of them on this hardware -- and docs/air.md
 * is precisely the document that would have to grow the evidence first. */
- (uint64_t)singleFPConfig { return 0; }
- (uint64_t)halfFPConfig   { return 0; }
- (uint64_t)doubleFPConfig { return 0; }

- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format
{
	(void)format;
	return 16;   /* a placeholder: the real figure is per format and belongs to Mesa */
}

/* Heaps are suballocation of one big allocation, and nothing here suballocates. (The K40, 2026-11-09:) a heap is
 * served as separate allocations through this device (AliothMetalHeap), and the size-and-align questions are answered
 * with what such an allocation takes, so an engine that sizes its heaps sizes them sensibly. */
- (id)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor
{
	AliothMetalHeap *heap = [[AliothMetalHeap alloc] init];

	heap->device = self;
	heap->size = [descriptor size];
	heap->storageMode = [descriptor storageMode];
	heap->cpuCacheMode = [descriptor cpuCacheMode];
	heap->hazardTrackingMode = [descriptor hazardTrackingMode];
	heap->type = [descriptor type];
	return heap;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(NSUInteger)options
{
	(void)options;
	return (MTLSizeAndAlign){ (length + 255) & ~(NSUInteger)255, 256 };
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d
{
	NSUInteger texel = alioth_texel_bytes([d pixelFormat]);
	NSUInteger faces = ([d textureType] == MTLTextureTypeCube || [d textureType] == MTLTextureTypeCubeArray) ? 6 : 1;
	NSUInteger total = 0;

	if (texel == 0) {
		texel = 4;      /* (a compressed or unusual format: an estimate rather than nothing) */
	}
	for (NSUInteger level = 0; level < MAX([d mipmapLevelCount], 1); level++) {
		total += MAX([d width] >> level, 1) * MAX([d height] >> level, 1) * MAX([d depth] >> level, 1) * texel;
	}
	total *= MAX([d arrayLength], 1) * faces * MAX([d sampleCount], 1);
	return (MTLSizeAndAlign){ (total + 4095) & ~(NSUInteger)4095, 4096 };
}

/* (the K40's) fences and events: see AliothMetalFence */
- (id)newFence
{
	AliothMetalFence *fence = [[AliothMetalFence alloc] init];

	fence->device = self;
	return fence;
}

- (id)newEvent
{
	AliothMetalEvent *event = [[AliothMetalEvent alloc] init];

	event->device = self;
	event->waiting = [[NSMutableArray alloc] init];
	return event;
}

- (id)newSharedEvent { return [self newEvent]; }

- (id)newSharedEventWithHandle:(id)handle
{
	(void)handle;
	RW_ONCE("a shared event from another process's handle; this driver's events live in one process, so there is none\n");
	return nil;
}

/*
 * ---- (2026-12-07, R-9 G3) MTLPixelFormatYCBCR8_420_2P (500): a 4:2:0 two-plane IOSurface sampled as RGB ----
 *
 * CoreAnimation's Metal compositor imports a '420v' or '420f' IOSurface -- a decoded photo (the home screen's wallpaper),
 * a video frame, a camera preview -- as ONE texture of Metal's private format 500 whenever the device is in family Apple1
 * (CA::OGL::four_cc_to_mtl_format: MetalLimits bit 0x4, set by new_metal_context from -supportsFamily:1001, which this
 * device answers YES at every profile), and its uber shader takes the sample as the colour: Apple's texture unit converts
 * YCbCr to RGB as it samples. (The builds that sample the planes as textures of their own -- fixed_frag's TimgA2*_Iybr
 * and _Iy3p, with a ycbcr_matrix buffer -- are another road, update_texture_plane's, and are served by the per-plane
 * import in alioth_drawable.m.) A refused texture is CA's "Failed to allocate MTLTexture from IOSurface" and the layer is
 * left empty. The A6xx texture unit has no such conversion, so the texture here is an RGBA8 copy converted on the
 * processor from the two planes -- the idea of upstream's HakiosMetalCA.m -hakiosShadowYCbCr: (oosexgang/hakios-xnu-kernel
 * common, components/metal/plugin; its iOS 27 code is not ported) -- with the matrix CoreAnimation itself reads for the
 * surface (IOSurfaceGetYCbCrMatrix, an H.273 code: 1 BT.709, 9 BT.2020, 7 SMPTE 240M, anything else or no answer BT.601;
 * CA::Render::iosurface_ycbcr_matrix) and the range of the FourCC ('420f' full, '420v' video), each 2x2 block of luma
 * with its one chroma sample. The copy is converted again before a command buffer that samples it is run once the
 * surface's seed has moved (-[AliothMetalCommandBuffer aliothYCbCrRefresh]): CA keeps a non-mipmapped IOSurface texture
 * over a seed change (update_surface compares seeds only for mipmapped ones), which is right for a texture over the
 * surface's memory and wrong for a copy.
 *
 * Boot-arg metal_ycbcr=1 (any process), or ca_metal=1's registration in backboardd; metal_ycbcr=0 never. Off, 500 is
 * refused as before (alioth_drawable.m rwd_format_of_metal). Only 500 over '420v'/'420f': the 10-bit and 4:4:4 formats CA
 * asks for on an Apple2 device (505 for 'x420', 503, 508) are still refused by name.
 */
#define ALIOTH_FOURCC_420V      0x34323076u     /* '420v': 8-bit 4:2:0, luma then interleaved Cb Cr, video range */
#define ALIOTH_FOURCC_420F      0x34323066u     /* '420f': the same, full range */

static unsigned alioth_ycbcr_live;      /* such copies alive (__atomic_*): none, and -commit looks for none */

static struct {
	uint32_t (*format)(void *);
	size_t (*planes)(void *);
	size_t (*plane_width)(void *, size_t), (*plane_height)(void *, size_t);
	size_t (*plane_row)(void *, size_t), (*plane_element)(void *, size_t);
	void *(*plane_base)(void *, size_t);
	uint32_t (*seed)(void *);
	int (*lock)(void *, uint32_t, uint32_t *), (*unlock)(void *, uint32_t, uint32_t *);
	int (*matrix)(void *, uint32_t *);      /* IOSurfaceGetYCbCrMatrix (SPI): 0 and an H.273 matrix code; may be absent */
} alioth_ycbcr_io;

/* the IOSurface calls by name (this library links no IOSurface.framework, as alioth_surface_calls further down) */
static BOOL
alioth_ycbcr_calls(void)
{
	static dispatch_once_t once;
	static BOOL all;

	dispatch_once(&once, ^{
		*(void **)&alioth_ycbcr_io.format = dlsym(RTLD_DEFAULT, "IOSurfaceGetPixelFormat");
		*(void **)&alioth_ycbcr_io.planes = dlsym(RTLD_DEFAULT, "IOSurfaceGetPlaneCount");
		*(void **)&alioth_ycbcr_io.plane_width = dlsym(RTLD_DEFAULT, "IOSurfaceGetWidthOfPlane");
		*(void **)&alioth_ycbcr_io.plane_height = dlsym(RTLD_DEFAULT, "IOSurfaceGetHeightOfPlane");
		*(void **)&alioth_ycbcr_io.plane_row = dlsym(RTLD_DEFAULT, "IOSurfaceGetBytesPerRowOfPlane");
		*(void **)&alioth_ycbcr_io.plane_element = dlsym(RTLD_DEFAULT, "IOSurfaceGetBytesPerElementOfPlane");
		*(void **)&alioth_ycbcr_io.plane_base = dlsym(RTLD_DEFAULT, "IOSurfaceGetBaseAddressOfPlane");
		*(void **)&alioth_ycbcr_io.seed = dlsym(RTLD_DEFAULT, "IOSurfaceGetSeed");
		*(void **)&alioth_ycbcr_io.lock = dlsym(RTLD_DEFAULT, "IOSurfaceLock");
		*(void **)&alioth_ycbcr_io.unlock = dlsym(RTLD_DEFAULT, "IOSurfaceUnlock");
		*(void **)&alioth_ycbcr_io.matrix = dlsym(RTLD_DEFAULT, "IOSurfaceGetYCbCrMatrix");
		all = alioth_ycbcr_io.format != NULL && alioth_ycbcr_io.planes != NULL && alioth_ycbcr_io.plane_width != NULL &&
		    alioth_ycbcr_io.plane_height != NULL && alioth_ycbcr_io.plane_row != NULL &&
		    alioth_ycbcr_io.plane_element != NULL && alioth_ycbcr_io.plane_base != NULL && alioth_ycbcr_io.seed != NULL &&
		    alioth_ycbcr_io.lock != NULL && alioth_ycbcr_io.unlock != NULL;
	});
	return all;
}

static BOOL
alioth_ycbcr_on(void)
{
	static dispatch_once_t once;
	static BOOL on;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;
		BOOL asked = NO, refused = NO;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0) {
			asked = strstr(args, "metal_ycbcr=1") != NULL;
			refused = strstr(args, "metal_ycbcr=0") != NULL;
		}
		if (refused || !(asked || alioth_ca_metal_armed)) {
			if (refused) {
				rw_print("metal_ycbcr=0: MTLPixelFormatYCBCR8_420_2P (500) is refused, as before\n");
			}
			return;
		}
		on = alioth_ycbcr_calls();
		rw_print("%s: %s\n", asked ? "metal_ycbcr=1" : "ca_metal=1", on ?
		    "a '420v'/'420f' IOSurface asked for as MTLPixelFormatYCBCR8_420_2P (500) is an RGBA8 copy converted from its "
		    "planes on the processor, again when the surface changes" :
		    "the IOSurface calls are missing: MTLPixelFormatYCBCR8_420_2P (500) stays refused");
	});
	return on;
}

/* 0, or -1 and why: a WxH texture of format 500 can be the copy of this surface at this plane; its matrix and range */
static int
alioth_ycbcr_check(void *s, NSUInteger plane, NSUInteger w, NSUInteger h, int *matrix, BOOL *full, char *why, size_t size)
{
	uint32_t fourcc = alioth_ycbcr_io.format(s), code = 0;

	if (fourcc != ALIOTH_FOURCC_420V && fourcc != ALIOTH_FOURCC_420F) {
		snprintf(why, size, "the surface is '%c%c%c%c' (%#x), and only '420v' and '420f' are converted",
		    (char)(fourcc >> 24), (char)(fourcc >> 16), (char)(fourcc >> 8), (char)fourcc, fourcc);
		return -1;
	}
	if (alioth_ycbcr_io.planes(s) != 2 || plane != 0) {
		snprintf(why, size, "plane %lu of a surface of %zu planes was asked for; the copy is of both planes, as plane 0",
		    (unsigned long)plane, alioth_ycbcr_io.planes(s));
		return -1;
	}
	if (alioth_ycbcr_io.plane_element(s, 0) != 1 || alioth_ycbcr_io.plane_element(s, 1) != 2) {
		snprintf(why, size, "its planes have elements of %zu and %zu bytes, not 1 (luma) and 2 (Cb Cr)",
		    alioth_ycbcr_io.plane_element(s, 0), alioth_ycbcr_io.plane_element(s, 1));
		return -1;
	}
	if (w == 0 || h == 0 || w > alioth_ycbcr_io.plane_width(s, 0) || h > alioth_ycbcr_io.plane_height(s, 0) ||
	    alioth_ycbcr_io.plane_width(s, 1) < (w + 1) / 2 || alioth_ycbcr_io.plane_height(s, 1) < (h + 1) / 2 ||
	    w > 16384 || h > 16384) {
		snprintf(why, size, "the descriptor's %lux%lu does not fit the surface's luma %zux%zu and chroma %zux%zu",
		    (unsigned long)w, (unsigned long)h, alioth_ycbcr_io.plane_width(s, 0), alioth_ycbcr_io.plane_height(s, 0),
		    alioth_ycbcr_io.plane_width(s, 1), alioth_ycbcr_io.plane_height(s, 1));
		return -1;
	}
	*full = fourcc == ALIOTH_FOURCC_420F;
	*matrix = 1;
	if (alioth_ycbcr_io.matrix != NULL && alioth_ycbcr_io.matrix(s, &code) == 0) {
		*matrix = code == 1 ? 2 : code == 9 ? 3 : code == 7 ? 4 : 1;
	}
	return 0;
}

static inline uint8_t
alioth_ycbcr_clamp(int v)
{
	return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)v;
}

/*
 * `rows` rows of RGBA8 from row `y0` of a 4:2:0 surface (locked by the caller) into `out`, w * 4 bytes a row. Fixed point
 * with 16 fractional bits: Y' = (Y - yo) ys, C' = (C - 128) cs; R = Y' + 2 (1 - Kr) Cr', B = Y' + 2 (1 - Kb) Cb',
 * G = Y' - 2 Kr (1 - Kr) / Kg Cr' - 2 Kb (1 - Kb) / Kg Cb' (Kg = 1 - Kr - Kb). Each 2x2 block of luma takes its one
 * chroma sample.
 */
static void
alioth_ycbcr_convert(const uint8_t *luma, size_t lrow, const uint8_t *chroma, size_t crow, size_t cw, size_t ch,
		     unsigned w, unsigned y0, unsigned rows, int matrix, BOOL full, uint8_t *out)
{
	/* Kr, Kb by matrix: -, BT.601, BT.709, BT.2020, SMPTE 240M */
	static const double k[5][2] = { { 0.299, 0.114 }, { 0.299, 0.114 }, { 0.2126, 0.0722 }, { 0.2627, 0.0593 },
					{ 0.212, 0.087 } };
	const double kr = k[matrix > 0 && matrix < 5 ? matrix : 1][0], kb = k[matrix > 0 && matrix < 5 ? matrix : 1][1];
	const double kg = 1.0 - kr - kb, cs = full ? 1.0 : 255.0 / 224.0, one = 65536.0;
	const int yo = full ? 0 : 16, ys = (int)(one * (full ? 1.0 : 255.0 / 219.0) + 0.5);
	const int rcr = (int)(one * 2.0 * (1.0 - kr) * cs + 0.5), bcb = (int)(one * 2.0 * (1.0 - kb) * cs + 0.5);
	const int gcr = (int)(one * 2.0 * kr * (1.0 - kr) / kg * cs + 0.5);
	const int gcb = (int)(one * 2.0 * kb * (1.0 - kb) / kg * cs + 0.5);

	for (unsigned j = 0; j < rows; j++) {
		const unsigned y = y0 + j;
		const uint8_t *yl = luma + (size_t)y * lrow;
		const uint8_t *cl = chroma + (size_t)MIN((size_t)(y / 2), ch - 1) * crow;
		uint8_t *o = out + (size_t)j * w * 4;

		for (unsigned i = 0; i < w; i++) {
			const size_t c = MIN((size_t)(i / 2), cw - 1) * 2;
			const int cb = cl[c] - 128, cr = cl[c + 1] - 128, yy = (yl[i] - yo) * ys + 32768;

			o[4 * i] = alioth_ycbcr_clamp((yy + rcr * cr) >> 16);
			o[4 * i + 1] = alioth_ycbcr_clamp((yy - gcr * cr - gcb * cb) >> 16);
			o[4 * i + 2] = alioth_ycbcr_clamp((yy + bcb * cb) >> 16);
			o[4 * i + 3] = 255;
		}
	}
}

/* a texture of format 500 over a 4:2:0 surface: its RGBA8 copy (-[AliothMetalTexture aliothYCbCrSurface:...]), or nil and
 * a line saying why */
- (id)aliothYCbCrTextureFor:(MTLTextureDescriptor *)d surface:(void *)s plane:(NSUInteger)p
{
	char why[256] = { 0 };
	int matrix = 1;
	BOOL full = NO;
	MTLTextureDescriptor *own;
	AliothMetalTexture *copy;

	if (s == NULL || alioth_ycbcr_check(s, p, [d width], [d height], &matrix, &full, why, sizeof(why)) != 0) {
		RW_AGAIN("no texture of MTLPixelFormatYCBCR8_420_2P (500) over IOSurface: %s\n", s == NULL ? "none given" : why);
		return nil;
	}
	if ([d textureType] != MTLTextureType2D || [d mipmapLevelCount] > 1 || [d sampleCount] > 1) {
		RW_AGAIN("no texture of MTLPixelFormatYCBCR8_420_2P (500): type %lu, %lu levels, %lu samples asked for; the copy "
			 "is one 2D level of one sample\n", (unsigned long)[d textureType], (unsigned long)[d mipmapLevelCount],
			 (unsigned long)[d sampleCount]);
		return nil;
	}
	own = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:[d width]
								height:[d height] mipmapped:NO];
	[own setUsage:MTLTextureUsageShaderRead];
	copy = [self newTextureWithDescriptor:own];
	if (copy == nil) {
		RW_AGAIN("no texture of MTLPixelFormatYCBCR8_420_2P (500): its %lux%lu RGBA8 copy could not be made\n",
			 (unsigned long)[d width], (unsigned long)[d height]);
		return nil;
	}
	if (![copy aliothYCbCrSurface:s matrix:matrix full:full]) {
		[copy release];
		RW_AGAIN("no texture of MTLPixelFormatYCBCR8_420_2P (500): the surface's planes could not be read\n");
		return nil;
	}
	{
		static _Atomic unsigned told;

		if (told < 4) {
			told++;
			rw_print("MTLPixelFormatYCBCR8_420_2P (500) over a %lux%lu '%s' IOSurface: an RGBA8 copy, %s %s range\n",
			    (unsigned long)[d width], (unsigned long)[d height], full ? "420f" : "420v",
			    matrix == 2 ? "BT.709" : matrix == 3 ? "BT.2020" : matrix == 4 ? "SMPTE 240M" : "BT.601",
			    full ? "full" : "video");
		}
	}
	return copy;
}

/*
 * The one method -[CAMetalLayer nextDrawable] asks of a device (docs/metal.md 10.46):
 * allocate_drawable_texture builds an ordinary MTLTextureDescriptor, sets its private
 * rotation/isDrawable/framebufferOnly/usage and sends this. The surface, its geometry and
 * every refusal live in src/alioth_drawable.m, because they answer CoreAnimation rather than
 * Metal; what is left here is the object, which has to be of this class.
 *
 * The refusal is printed rather than returned silently, and that is not a style choice:
 * CoreAnimation does not test what it gets back, so a bare nil becomes a CAMetalDrawable
 * whose -texture is nil, and the application finds out later and somewhere else.
 */
/* (2026-12-13, S2.4) counted and timed for ca_frames=1's long-frame line; the import itself is the next method */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(void *)s plane:(NSUInteger)p
{
	HM_SCOPE(HM_TEXTURE);
	uint64_t began = mach_absolute_time();
	id made = [self aliothTextureFor:d iosurface:s plane:p allowShadow:YES];

	alioth_frame_count(FC_SURFACES, 1);
	alioth_frame_count(FC_SURFACE_T, mach_absolute_time() - began);
	return made;
}

- (id)aliothTextureFor:(MTLTextureDescriptor *)d iosurface:(void *)s plane:(NSUInteger)p allowShadow:(BOOL)allow
{
	char why[512] = { 0 };
	struct rwd_surface took;
	struct rwa_texture_shape shape;   /* this file's own declaration; rwd_texture_shape is the
					   * same layout under the other file's name, and the cast
					   * below is the one place the two meet */
	struct rwa_texture *texture;

	if (_mesa == NULL) {
		rw_print("a drawable's texture needs the compiler library\n");
		return nil;
	}
	/* (the K40's) a plane of a surface of several -- a video frame's, through CVMetalTextureCache -- said as it comes
	 * (CoreAnimation's drawables, BGRA8 and its sRGB view, are not) */
	if (p != 0 || ([d pixelFormat] != MTLPixelFormatBGRA8Unorm && [d pixelFormat] != MTLPixelFormatBGRA8Unorm_sRGB)) {
		RW_AGAIN("a texture over plane %lu of an IOSurface asked for: MTLPixelFormat %lu, %lux%lu, usage %#lx\n",
			 (unsigned long)p, (unsigned long)[d pixelFormat], (unsigned long)[d width], (unsigned long)[d height],
			 (unsigned long)[d usage]);
	}
	/* (2026-12-07, R-9 G6) CoreAnimation's get_surface (the display's framebuffer surfaces) and allocate_drawable_texture
	 * set the descriptor's private rotation; this import lays the texture over the surface as its rows lie and turns
	 * nothing. Said when one comes that is not 0, so that S2 shows whether this panel's compositor asks for it. */
	if ([d respondsToSelector:@selector(rotation)]) {
		NSUInteger rotation = ((NSUInteger (*)(id, SEL))objc_msgSend)(d, @selector(rotation));

		if (rotation != 0) {
			RW_AGAIN("a texture over an IOSurface asked for with rotation %lu (MTLPixelFormat %lu, %lux%lu): not applied, "
				 "the texture is the surface as its rows lie\n", (unsigned long)rotation, (unsigned long)[d pixelFormat],
				 (unsigned long)[d width], (unsigned long)[d height]);
		}
	}
	/* (2026-12-07, R-9 G3) MTLPixelFormatYCBCR8_420_2P with metal_ycbcr=1 or ca_metal=1: an RGBA8 copy of the surface's
	 * two planes (-aliothYCbCrTextureFor:...); off, refused below as before */
	if ([d pixelFormat] == ALIOTH_YCBCR8_420_2P && alioth_ycbcr_on()) {
		return [self aliothYCbCrTextureFor:d surface:s plane:p];
	}
	memset(&shape, 0, sizeof(shape));
	shape.pixel_format = (unsigned)[d pixelFormat];
	shape.type = (unsigned)[d textureType];
	shape.width = (unsigned)[d width];
	shape.height = (unsigned)[d height];
	shape.depth = (unsigned)[d depth];
	shape.array_length = (unsigned)[d arrayLength];
	shape.mip_levels = (unsigned)[d mipmapLevelCount];
	shape.sample_count = (unsigned)[d sampleCount];
	/*
	 * (The K40: a texture over an IOSurface can always be drawn into. CAMetalLayer's drawable with framebufferOnly NO
	 * came with a usage that did not say so, and its first draw was refused -- "made without
	 * MTLTextureUsageRenderTarget" -- while a pass that only cleared it went through, Metal Check 2026-11-08.)
	 */
	shape.usage = (unsigned)([d usage] | MTLTextureUsageRenderTarget);
	/*
	 * (the K40's) MTLTextureUsageUnknown (0) is Metal's "anything", and stays that: the RenderTarget above would have
	 * narrowed it to drawing alone. CVMetalTextureCache's textures of a video frame's planes came so, and a kernel that
	 * read the luma plane was refused for want of ShaderRead (System Check metal.cvtexture, 11-10).
	 */
	if ([d usage] == MTLTextureUsageUnknown) {
		shape.usage = (unsigned)(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget);
	}
	texture = rwd_texture_for_surface(_mesa, s, p, (const struct rwd_texture_shape *)&shape,
					  &took, why, sizeof(why));
	if (texture == NULL) {
		/*
		 * (the K40's) A surface around memory of the process's own -- Core Image wraps the bitmap of the CGImage it
		 * renders into one (SpriteKit's textureFromNode: then .CGImage, System Check spritekit.texture with
		 * metal_profile=1) -- is refused by the kernel: the GPU cannot take such memory (alioth_drawable.m says
		 * which answer that is). An ordinary texture stands in for it: filled from it now, written back into it after
		 * each command buffer that draws or computes into it (a SHADOW, -aliothShadowSurface:plane:).
		 */
		if (allow && strstr(why, "wraps memory of the process's own") != NULL) {
			MTLTextureDescriptor *own = [[d copy] autorelease];
			AliothMetalTexture *shadow;

			[own setUsage:[d usage] | MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead |
			    MTLTextureUsageShaderWrite];
			shadow = [self newTextureWithDescriptor:own];
			if (shadow != nil && [shadow aliothShadowSurface:s plane:p]) {
				RW_ONCE("a texture over an IOSurface of the process's own memory: an ordinary texture in its "
					"place, filled from it and written back after each command buffer that draws into it\n");
				return shadow;
			}
			[shadow release];
		}
		RW_AGAIN("no drawable: %s\n", why);
		return nil;
	}
	{
		/* (the K40: which IOSurface, for the display's "surfaces in layers" lines -- the first few) */
		static _Atomic unsigned told;

		if (told < 4) {
			told++;
			rw_print("a texture over IOSurface %u (%ux%u, rows of %u bytes, format %#x, %u planes), GPU buffer %u\n",
			    took.surface, took.width, took.height, took.rowBytes, took.pixelFormat, took.planes, took.handle);
		}
	}
	AliothMetalTexture *made = [[AliothMetalTexture alloc] initWithAliothDevice:self texture:texture shape:&shape];

	[made aliothSetImportedSurface:s];
	/*
	 * (11-19) A CAMetalLayer's drawable (the descriptor's private isDrawable, plane 0): only GPUs touch its pixels --
	 * the app draws into it through this driver, and a processor read or write of ours maps the GPU's buffer, which the
	 * kernel sees (b->seen). Said to the kernel ("HakiosGPUOnly"), whose cache pass then need not push it out of this
	 * processor's cache every gpu_push_ms for writers that say nothing (boot-arg gpu_push_gpuonly=1): the census of
	 * 11-19 night measured those pushes of drawables at 12 GB in 5 s while Flutter animates. A video frame's planes
	 * (CVMetalTextureCache: written by a processor) are not drawables and are not said so.
	 */
	/*
	 * (11-19, census c4) ... and plane 0 of any surface the app asked for as a RENDER TARGET (its own usage, before this
	 * driver adds RenderTarget above): Flutter's FlutterMetalLayer makes its own IOSurfaces and draws into them -- no
	 * isDrawable -- and those were the 10.8 MB surfaces pushed 1133 times in 5 s while it animated. A processor that
	 * writes one through IOSurfaceLock moves its seed (pushed for that); a video frame's planes (CVMetalTextureCache)
	 * come as ShaderRead textures and are not said so.
	 */
	BOOL drawable = [d respondsToSelector:@selector(isDrawable)] && ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(isDrawable));

	if (p == 0 && (drawable || ([d usage] & MTLTextureUsageRenderTarget))) {
		static void (*set_value)(void *, CFStringRef, CFTypeRef);
		static dispatch_once_t once;
		/* (CoreAnimation keeps a few drawables' surfaces and comes back with them: each said once, not every frame --
		 * a pointer seen again that is another surface by now is only left unsaid, which is the old road) */
		static void *said[16];
		static _Atomic unsigned next;
		BOOL known = NO;

		dispatch_once(&once, ^{
			set_value = (void (*)(void *, CFStringRef, CFTypeRef))dlsym(RTLD_DEFAULT, "IOSurfaceSetValue");
		});
		for (unsigned i = 0; i < 16 && !known; i++) {
			known = __atomic_load_n(&said[i], __ATOMIC_RELAXED) == s;
		}
		if (set_value != NULL && !known) {
			set_value(s, CFSTR("HakiosGPUOnly"), kCFBooleanTrue);
			__atomic_store_n(&said[next++ % 16], s, __ATOMIC_RELAXED);
		}
	}
	return made;
}
- (id)newBufferWithIOSurface:(void *)surface        { (void)surface; return nil; }
- (id)newBufferWithBytesNoCopy:(void *)bytes
			length:(NSUInteger)length
		       options:(NSUInteger)options
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	HM_SCOPE(HM_BUFFER);
	/* (12-09, W9) said, because one caller does not look at the answer: CI::MetalContext::set_bitmap_destination
	 * (CoreImage 0x194b1dd2c) wraps a -render:toBitmap: bitmap whose address and length are whole pages (and rows a
	 * multiple of 64 bytes) with this + -newTextureWithDescriptor:offset:bytesPerRow:, keeps the nil texture as its
	 * destination, and the bitmap is never written (System Check 1.5 pix.ci: 64x64 RGBAf outputs empty, the 8x8 and 64x1
	 * ones drawn) */
	if (!alioth_nocopy_on()) {
		(void)bytes; (void)options; (void)deallocator;
		RW_AGAIN("newBufferWithBytesNoCopy (%lu bytes) asked for: nil -- wrapping the caller's own pages needs the kernel "
			 "to map them, not yet (Core Image's page-aligned -render:toBitmap: destinations stay unwritten; "
			 "metal_nocopy=1 mirrors them)\n", (unsigned long)length);
		return nil;   /* wrapping the caller's own pages needs the kernel to map them: not yet */
	}
	/*
	 * (12-09, W9 A3.2) metal_nocopy=1: a MIRROR (AliothMirror): the caller's pages, which -contents answers, and a buffer
	 * of the compiler library's the GPU binds, kept in step around each command buffer. Metal's own rules first: an
	 * address and a length of whole pages, and storage the processor shares (shared, or managed with -didModifyRange:).
	 */
	NSUInteger page = (NSUInteger)getpagesize(), storage = (options >> MTLResourceStorageModeShift) & 0xf;

	if (bytes == NULL || length == 0 || ((uintptr_t)bytes & (page - 1)) != 0 || (length & (page - 1)) != 0) {
		RW_AGAIN("newBufferWithBytesNoCopy (%p, %lu bytes): nil -- Metal wants an address and a length of whole pages "
			 "(%lu bytes)\n", bytes, (unsigned long)length, (unsigned long)page);
		return nil;
	}
	if (storage != MTLStorageModeShared && storage != 1 /* MTLStorageModeManaged */) {
		RW_AGAIN("newBufferWithBytesNoCopy (%lu bytes, storage mode %lu): nil -- memory the caller allocated is shared "
			 "or managed, never private or memoryless\n", (unsigned long)length, (unsigned long)storage);
		return nil;
	}
	AliothMetalBuffer *buffer = [[AliothMetalBuffer alloc] initWithDevice:self gpu:_gpu length:length];

	if (buffer != nil && ![buffer aliothMirror:bytes managed:storage == 1 deallocator:deallocator]) {
		[buffer release];
		return nil;
	}
	return buffer;
}
/* (2026-12-10, W10 P7.1) each nil below is counted and said once by alioth_refused; nil is the loud answer already, so
 * metal_strict=1 changes nothing here */
- (id)newIndirectCommandBufferWithDescriptor:(id)d
			      maxCommandCount:(NSUInteger)count
				      options:(NSUInteger)options
{
	(void)d; (void)count; (void)options;
	(void)alioth_refused(RF_ICB, self, _cmd, "indirect command buffers are not implemented: nil");
	return nil;
}
- (id)newIndirectCommandBufferWithDescriptor:(id)d
				    maxCount:(NSUInteger)count
				     options:(NSUInteger)options
{
	(void)d; (void)count; (void)options;
	(void)alioth_refused(RF_ICB, self, _cmd, "indirect command buffers are not implemented: nil");
	return nil;
}
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)b
{
	(void)b;
	(void)alioth_refused(RF_ICB, self, _cmd, "indirect command buffers are not implemented: nil");
	return nil;
}
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)b
{
	(void)b;
	(void)alioth_refused(RF_ICB, self, _cmd, "indirect command buffers are not implemented: nil");
	return nil;
}
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)t { (void)t; return nil; }
- (id)newVisibleFunctionTableWithDescriptor:(id)d
{
	(void)d;
	(void)alioth_refused(RF_FUNCTION_TABLES, self, _cmd, "function tables are not implemented: nil");
	return nil;
}
- (id)newIntersectionFunctionTableWithDescriptor:(id)d
{
	(void)d;
	(void)alioth_refused(RF_FUNCTION_TABLES, self, _cmd, "function tables are not implemented: nil");
	return nil;
}

/*
 * The last paths in the chain that would still abort.
 *
 * Asking the device whether it responds to these says yes -- they are real entries in
 * _MTLDevice's method list -- and calling one aborts, because each body is
 * [self doesNotRecognizeSelector:_cmd]. Seven methods of _MTLDevice are abstract in that
 * way (tools/metal/absmeth.py), one of them is -initWithAcceleratorPort: which this driver
 * implements, and the other six are these: ray tracing. Overriding them to decline turns the
 * last aborting paths into ordinary nil, which is what the "0 unanswered" measurement needs
 * in order to mean anything.
 */
- (id)newAccelerationStructureWithSize:(NSUInteger)size
{
	(void)size;
	(void)alioth_refused(RF_RAY_TRACING, self, _cmd, "ray tracing is not implemented: nil");
	return nil;
}
- (id)newAccelerationStructureWithSize:(NSUInteger)size resourceIndex:(NSUInteger)index
{
	(void)size; (void)index;
	(void)alioth_refused(RF_RAY_TRACING, self, _cmd, "ray tracing is not implemented: nil");
	return nil;
}
- (id)newAccelerationStructureWithSize:(NSUInteger)size withDescriptor:(id)descriptor
{
	(void)size; (void)descriptor;
	(void)alioth_refused(RF_RAY_TRACING, self, _cmd, "ray tracing is not implemented: nil");
	return nil;
}
- (id)newAccelerationStructureWithBuffer:(id)buffer offset:(NSUInteger)offset
{
	(void)buffer; (void)offset;
	(void)alioth_refused(RF_RAY_TRACING, self, _cmd, "ray tracing is not implemented: nil");
	return nil;
}
- (id)newAccelerationStructureWithBuffer:(id)buffer
				  offset:(NSUInteger)offset
			   resourceIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	(void)alioth_refused(RF_RAY_TRACING, self, _cmd, "ray tracing is not implemented: nil");
	return nil;
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size
{
	(void)size;
	return (MTLSizeAndAlign){ 0, 0 };
}

- (BOOL)metalAssertionsEnabled { return _assertions; }
- (void)setMetalAssertionsEnabled:(BOOL)enabled { _assertions = enabled; }

/* Without this the device inherits _MTLDevice's own answer, which is "Apple GPU" -- true of
 * the code and false of the hardware. The name is Mesa's renderer string for this chip
 * (docs/air.md: `Adreno 7c+ Gen 3, chip 0x06030500`), and the identifier beside it is asked
 * of the kernel rather than written down, so a different phone says something different.
 * Nothing in Metal's registration reads this; a person reading a log does. */
- (NSString *)name
{
	uint64_t chip = 0;

	if (gpu_param(_gpu, 0x03, &chip)) {
		return [NSString stringWithFormat:@"Adreno 650 (chip %#x, K40)",
				 (unsigned)(chip & 0xffffffffu)];
	}
	return @"Adreno (K40; the GPU is not started)";
}

/*
 * The answer that could not be "nothing", and the first place in this driver where that is
 * true. logs/210311-run.log is backboardd dying every ten seconds on
 *
 *   signal 11 at 0x10, pc 0x181a3ca3c, called from 0x18847f6dc
 *
 * which is MTLPipelineLibraryBuilder::newLibraryWithFile + 836, reached from
 * CA::OGL::new_metal_context + 1808 -- QuartzCore asking this device for the precompiled
 * pipelines of its own default.pipelinelib. Nothing of ours is on that stack:
 * -[_MTLDevice newPipelineLibraryWithFilePath:error:] is three instructions (0x181a3d9b0,
 * `mov x1, x0; ldr x0, [x0, #0x180]; b`) that hand the device and its own builder ivar to
 * Apple's C++, which gets as far as parsing pipelines.desc out of the image and then asks us
 * one question. The three instructions that matter:
 *
 *   0x181a3c9ec  objc_opt_respondsToSelector(device, "targetDeviceInfo")   -> YES
 *   0x181a3c9f8  objc_msgSend$targetDeviceInfo                             -> NULL
 *   0x181a3ca3c  ldr x8, [x23, #0x10]                                      -> 0x10
 *
 * Both halves of that are Apple's. `_MTLDevice` HAS an entry for -targetDeviceInfo and its
 * body is `mov x0, #0; ret` (0x181aa8d98 -- tools/metal/absmeth.py calls that a nil-stub),
 * so the runtime answers the question YES on our behalf and the pointer is NULL; and the
 * caller treats a YES as a promise and dereferences what comes back. Declining is therefore
 * not on the table: returning nil IS what crashes, and the only way to make the runtime say
 * NO would be to lie in -respondsToSelector:, which would also lie to every caller that
 * does not ask first. Of the eight objc_opt_respondsToSelector sites in all of
 * Metal.framework this is the only one whose answer is a raw pointer rather than a scalar or
 * an object -- the other seven ask about -shaderDebugInfoCaching, -maximumComputeSubstreams
 * (twice), -presentWithOptions: (twice), -boolValue and one selector held in a register.
 *
 * The shape can recur, and the population is counted rather than feared: of `_MTLDevice`'s
 * 522 instance methods 74 are nil-stubs, and 14 of those are declared to return a raw
 * pointer (absmeth.py joined to protometh.py by implementation address). Thirteen of the
 * fourteen are the pipeline-cache key family -- `*FunctionKeyWith...:keySize:` and
 * `get*FunctionId:compilerOptions:compilerOptionsSize:` -- which is reached only once a
 * pipeline cache actually holds something; this is the fourteenth, and the first one
 * anything asked for.
 *
 * So the struct is real, and its contents are the ones Apple's own code writes in the branch
 * it takes for a device that does not respond (0x181a3ca04): zero, zero, and the device's
 * -name with the spaces removed. Its shape is known twice over, from two sources that agree
 * -- that branch, which builds one on its own stack, and the type MTLDeviceSPI records for
 * this method, `r^{MTLTargetDeviceArch=QI*}16@0:8`. Each field by its reader:
 *
 *   +0x00  nobody on this path reads it, and Apple's branch writes 0.
 *   +0x08  read by -[_MTLPipelineCache initWithFilePath:readOnly:deviceInfo:] (0x181a3b720),
 *          which pairs it with 1 into an MTLCompilerCache::Version for
 *          MTLCompilerCache::createPipelineDataCache. That version decides whether a cache
 *          FILE is stale; this cache is opened read-only (w3=1 at 0x181a3ca64) over a file
 *          no image here has, so there is nothing for it to invalidate, and 0 is the number
 *          Apple's own branch uses. It becomes a real question the day this driver WRITES a
 *          pipeline cache, and not before.
 *   +0x10  formatted into "%s/pipelines.%s" (0x181a3ca48) -- the per-GPU cache file inside
 *          QuartzCore.framework/default.pipelinelib. It must be a C string and not NULL:
 *          Metal's second cache, the one for `functions`, it builds with a zeroed struct and
 *          an EMPTY name itself (0x181a3ca7c), which is the measurement that says a zeroed
 *          struct is acceptable to _MTLPipelineCache.
 *
 * What this buys is a refusal with a reason instead of a crash, and the refusal is the
 * honest one: that image ships `functions` and `pipelines.desc` and no pipelines.* for any
 * GPU at all (not even the A11 this phone was born with), so the cache comes back nil,
 * Metal fills the NSError with "Could not open pipeline cache file: %s" (code 6,
 * 0x181a3cb2c), and QuartzCore logs "Metal failed to load pipeline library: %s" and carries
 * on -- 0x18847f6f0 is a `cbnz`, not an assert. Nothing is lost by it: a precompiled
 * pipeline in that cache would be A11 machine code, which this driver could not run anyway.
 * The pipelines CoreAnimation needs get compiled the ordinary way, through
 * -newRenderPipelineStateWithDescriptor: and AIR.
 */
- (const struct MTLTargetDeviceArch *)targetDeviceInfo
{
	/* The whole point of this method is that a NULL here is fatal, so it must not depend on
	 * an initialiser having run: an object built with plain -init rather than Metal's
	 * -initWithAcceleratorPort: has a zeroed ivar, and an empty name is what Apple's own
	 * second cache passes for itself anyway. The array is zeroed by the runtime, so it
	 * already spells "". */
	if (_target.name == NULL) {
		_target.name = _targetName;
	}
	RW_ONCE("Metal asked for targetDeviceInfo (pipelines.%s); it is answered "
		"with a real struct because Apple's own answer here is a NULL this driver does "
		"not get to decline\n", _target.name);
	return &_target;
}

/* The two buffer entry points of MTLDevice that nothing in the chain answers. Anything
 * Metal would ask about storage modes is answered by the buffer itself. */
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
	HM_SCOPE(HM_BUFFER);
	AliothMetalBuffer *buffer = [[AliothMetalBuffer alloc] initWithDevice:self gpu:_gpu length:length];

	(void)options;   /* every allocation here is CPU-visible; the buffer says so honestly */
	/* (2026-12-22, issue #11; the default since 12-23) zeros, written by the processor outside the library's lock
	 * (alioth_zero_new). -newBufferWithBytes: below fills its own at once and is not zeroed first. */
	if (buffer != nil && alioth_zero_new() && [buffer contents] != NULL) {
		memset([buffer contents], 0, length);
	}
	return buffer;
}

- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(NSUInteger)options
{
	HM_SCOPE(HM_BUFFER);
	AliothMetalBuffer *buffer = [[AliothMetalBuffer alloc] initWithDevice:self gpu:_gpu length:length];

	(void)options;
	if (buffer != nil && bytes != NULL && [buffer contents] != NULL) {
		memcpy([buffer contents], bytes, length);
	}
	return buffer;
}

/* Profile 0's own table says maxVertexAmplificationCount is 1, so anything above one is
 * not supported, and saying otherwise would be a lie Metal would act on. */
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count
{
	return count <= 1;
}

@end

@implementation AliothMetalBuffer

+ (void)load
{
	Protocol *p = objc_getProtocol("MTLBuffer");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLBuffer) refused\n");
	}
}

- (instancetype)initWithDevice:(AliothMetalDevice *)device
			   gpu:(io_connect_t)gpu
			length:(NSUInteger)length
{
	struct gem_new request = { .size = length, .flags = 0, .handle = 0 };
	size_t size = sizeof(request);

	self = [super init];
	if (self == nil) {
		return nil;
	}

	/* Two ways to the same kernel. When the compiler library is loaded, the memory comes
	 * from Mesa, because only such a buffer can be handed to a dispatch; without it the
	 * kernel's GEM interface is used directly, so that a device with no GPU library still
	 * gives memory a program can write. Which one happened is visible in -mesaBuffer. */
	if (mesa_available() && [device mesaDevice] != NULL) {
		char why[256] = { 0 };

		_mesa = mesa.buffer_create([device mesaDevice], length, why, sizeof(why));
		if (_mesa == NULL) {
			rw_print("Mesa would not allocate %lu bytes: %s\n",
			         (unsigned long)length, why);
			[self release];
			return nil;
		}
		_owner = device;
		_length = length;
		_contents = mesa.buffer_map(_mesa);
		_accounted = length;    /* (2026-12-10, W10 P7.1: alioth_allocated, given back at -dealloc) */
		__atomic_fetch_add(&alioth_allocated[0], _accounted, __ATOMIC_RELAXED);
		return self;
	}
	if (gpu == IO_OBJECT_NULL || length == 0) {
		rw_print("a buffer of %lu bytes needs a gpu client\n",
		         (unsigned long)length);
		[self release];
		return nil;
	}
	if (IOConnectCallStructMethod(gpu, kMsmGemNew, &request, sizeof(request), &request,
				      &size) != KERN_SUCCESS || request.handle == 0) {
		rw_print("the kernel would not allocate %lu bytes\n",
		         (unsigned long)length);
		[self release];
		return nil;
	}
	_owner = device;
	_gpu = gpu;
	_handle = request.handle;
	_length = length;
	_accounted = length;    /* (2026-12-10, W10 P7.1) */
	__atomic_fetch_add(&alioth_allocated[0], _accounted, __ATOMIC_RELAXED);

	/* the address the GPU will see, which is what a command stream carries */
	struct gem_info info = { .handle = _handle, .info = MSM_INFO_GET_IOVA };

	size = sizeof(info);
	if (IOConnectCallStructMethod(gpu, kMsmGemInfo, &info, sizeof(info), &info,
				      &size) == KERN_SUCCESS) {
		_iova = info.value;
	}

	/* and the address this processor will see: the mapping is as the memory is made,
	 * write-combined, exactly as Mesa takes it */
	mach_vm_address_t address = 0;
	mach_vm_size_t mapped = 0;

	if (IOConnectMapMemory64(gpu, _handle, mach_task_self(), &address, &mapped,
				 kIOMapAnywhere) == KERN_SUCCESS) {
		_contents = (void *)(uintptr_t)address;
	} else {
		rw_print("buffer %u is allocated but could not be mapped\n", _handle);
	}
	return self;
}

- (struct rwa_buffer *)mesaBuffer
{
	return _mesa;
}

/* (2026-12-10, W11 A2) metal_draw_lean=1: -runDraw:'s read of a buffer's rwa_buffer -- for this class (it has no
 * subclass) the ivar -mesaBuffer returns, set once in -init, read where a message was sent; any other object gets the
 * message as before */
static struct rwa_buffer *
alioth_rwa_buffer(id b)
{
	static Class cls;

	if (cls == Nil) {
		cls = [AliothMetalBuffer class];
	}
	return b != nil && object_getClass(b) == cls ? ((AliothMetalBuffer *)b)->_mesa : [b mesaBuffer];
}

- (void)dealloc
{
	/* (12-10, W10 P4.3) out of the argument buffers' sets before anything of it goes: an argument buffer's own set, a
	 * mirror out of every set (a command buffer's run may be looking through them) */
	alioth_arg_forget_holder(self);
	if (_caller != NULL) {
		alioth_arg_forget_mirror(self);
	}
	/* (2026-12-10, W10 P7.1) its bytes out of the device's count, and back to its heap (metal_honest_caps=1) */
	__atomic_fetch_sub(&alioth_allocated[0], _accounted, __ATOMIC_RELAXED);
	if (_heap != nil) {
		[_heap aliothGiveBack:_heapBytes];
		[_heap release];
	}
	if (_mesa != NULL) {
		mesa.buffer_destroy(_mesa);
		if (_caller != NULL) {
			/* (12-09, metal_nocopy=1) a mirror: no texture is over it any more (each retains it); the caller's pages
			 * go to their deallocator, as Metal does when the buffer goes */
			if (_mirrorTextures != NULL) {
				CFRelease(_mirrorTextures);
			}
			__atomic_fetch_sub(&alioth_mirrors, 1, __ATOMIC_RELAXED);
			if (_callerFree != NULL) {
				_callerFree(_caller, _length);
				[_callerFree release];
			}
		}
		[super dealloc];
		return;
	}
	if (_contents != NULL) {
		IOConnectUnmapMemory64(_gpu, _handle, mach_task_self(),
				       (mach_vm_address_t)(uintptr_t)_contents);
	}
	if (_handle != 0) {
		struct gem_close request = { .handle = _handle, .pad = 0 };
		size_t size = sizeof(request);

		IOConnectCallStructMethod(_gpu, kDrmGemClose, &request, sizeof(request), &request,
					  &size);
	}
	[super dealloc];
}

/* (12-09, metal_nocopy=1) a mirror's contents are the caller's own pages, as Metal promises; the GPU's copy is
 * -aliothGPUContents */
- (void *)contents          { return _caller != NULL ? _caller : _contents; }
- (NSUInteger)length        { return _length; }
- (id)device                { return _owner; }
- (uint64_t)gpuAddress      { return _iova; }
- (NSUInteger)allocatedSize { return _length; }
- (void *)aliothGPUContents { return _contents; }
- (BOOL)aliothIsMirror      { return _caller != NULL; }

/* The memory is write-combined and the GPU reads it through no cache of ours, so there is
 * nothing to push out; saying so is not the same as doing nothing by accident. (12-09,
 * metal_nocopy=1) A managed mirror's range is noted: it is what the next command buffer that
 * uses it copies into the GPU's copy. */
- (void)didModifyRange:(NSRange)range
{
	if (_caller == NULL || !_managed || range.length == 0) {
		return;
	}
	pthread_mutex_lock(&alioth_mirror_lock);
	_dirtyFrom = MIN(_dirtyFrom, MIN(range.location, _length));
	_dirtyTo = MAX(_dirtyTo, MIN(range.location + range.length, _length));
	pthread_mutex_unlock(&alioth_mirror_lock);
}

/*
 * (12-09, W9 A3.2) metal_nocopy=1: this buffer is the GPU's copy of the caller's `bytes` (AliothMirror). Filled at the
 * first command buffer that uses it, not here: nothing reads it before. Managed storage: the whole at that first use,
 * then what -didModifyRange: names.
 */
- (BOOL)aliothMirror:(void *)bytes managed:(BOOL)managed deallocator:(void (^)(void *, NSUInteger))deallocator
{
	if (_mesa == NULL || _contents == NULL) {
		rw_print("metal_nocopy: a no-copy buffer of %lu bytes needs a buffer of the compiler library for the GPU's copy; "
		         "nil\n", (unsigned long)_length);
		return NO;
	}
	_caller = bytes;
	_callerFree = [deallocator copy];
	_managed = managed;
	_dirtyFrom = 0;
	_dirtyTo = _length;
	_mirrorTextures = CFSetCreateMutable(NULL, 0, NULL);
	__atomic_fetch_add(&alioth_mirrors, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&alioth_mirror_counts[0], 1, __ATOMIC_RELAXED);     /* (W10 P0.3) */
	RW_AGAIN("metal_nocopy=1: a no-copy buffer of %lu bytes%s is mirrored (the caller's pages and the GPU's copy)\n",
		 (unsigned long)_length, managed ? " (managed)" : "");
	return YES;
}

- (uint64_t *)aliothMirrorSerials { return _mirrorSerial; }

/* (under alioth_mirror_lock) the caller's bytes into the GPU's copy: all of them (shared storage: the processor may have
 * written any), or a managed buffer's named range */
- (void)aliothMirrorUpload
{
	if (_caller == NULL) {
		return;
	}
	if (!_managed) {
		memcpy(_contents, _caller, _length);
		alioth_mirror_count(2, _length);
		return;
	}
	if (_dirtyTo > _dirtyFrom) {
		memcpy((char *)_contents + _dirtyFrom, (const char *)_caller + _dirtyFrom, _dirtyTo - _dirtyFrom);
		alioth_mirror_count(2, _dirtyTo - _dirtyFrom);
	}
	_dirtyFrom = _length;
	_dirtyTo = 0;
}

/* (under alioth_mirror_lock) the GPU's copy into the caller's bytes, after the GPU's writes to it when `wait` (from a
 * command buffer's run: an earlier one may still be at it) */
- (void)aliothMirrorCopyBack:(BOOL)wait
{
	char why[256] = { 0 };

	if (_caller == NULL) {
		return;
	}
	if (wait && mesa.buffer_wait != NULL && mesa.buffer_wait(_mesa, 0, why, sizeof(why)) != 0) {
		RW_AGAIN("metal_nocopy: a no-copy buffer's GPU writes could not be waited for (%s); copied back as they are\n",
			 why);
	}
	memcpy(_caller, _contents, _length);
	alioth_mirror_count(4, _length);
}

- (void)aliothMirrorAdd:(id)texture
{
	pthread_mutex_lock(&alioth_mirror_lock);
	if (_mirrorTextures != NULL) {
		CFSetAddValue(_mirrorTextures, texture);
	}
	pthread_mutex_unlock(&alioth_mirror_lock);
}

- (void)aliothMirrorRemove:(id)texture
{
	pthread_mutex_lock(&alioth_mirror_lock);
	if (_mirrorTextures != NULL) {
		CFSetRemoveValue(_mirrorTextures, texture);
	}
	pthread_mutex_unlock(&alioth_mirror_lock);
}

- (void)aliothMirrorSettleTextures
{
	CFIndex n = _mirrorTextures != NULL ? CFSetGetCount(_mirrorTextures) : 0;
	const void *small[16], **all = n <= 16 ? small : hm_malloc(8788, (size_t)n * sizeof(void *));

	if (n == 0 || all == NULL) {
		return;
	}
	CFSetGetValues(_mirrorTextures, all);
	for (CFIndex i = 0; i < n; i++) {
		alioth_mirror_settle_one((id)all[i]);
	}
	if (all != small) {
		hm_free(all);
	}
}

/* What was asked for does not change what was given: every allocation here is one kind of
 * memory, and the honest answer is the kind it is. */
- (NSUInteger)storageMode        { return 0; }   /* MTLStorageModeShared */
- (NSUInteger)cpuCacheMode       { return 1; }   /* MTLCPUCacheModeWriteCombined */
- (NSUInteger)resourceOptions    { return 0; }
- (NSUInteger)hazardTrackingMode { return 0; }   /* MTLHazardTrackingModeDefault */

/* MTLPurgeableStateNonVolatile (2), whatever was asked for, and that is the answer and not
 * a refusal: this memory is never volatile -- the kernel holds it from kMsmGemNew to
 * kDrmGemClose -- so there is no state for a caller to change and none to report but this
 * one. (Zero, which this used to answer, is not an MTLPurgeableState at all, and Metal has
 * a path that then believes the resource was purged: see -addPurgedResource: on the command
 * buffer.) */
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
/* (2026-12-10, W10 P7.1) the heap it was made from: set only with metal_honest_caps=1 (AliothMetalHeap), nil otherwise
 * as before */
- (id)heap                      { return _heap; }
- (void)aliothSetHeap:(id)heap bytes:(uint64_t)bytes
{
	_heap = [heap retain];
	_heapBytes = bytes;
}
- (NSUInteger)heapOffset        { return 0; }
- (BOOL)isAliasable             { return NO; }
- (void)makeAliasable           { }

/*
 * What <MTLResourceSPI> and <MTLBuffer> require and nothing in this chain answered: ten
 * methods, every one of them an abort in whatever daemon asked first. They are answers, and
 * most of them are true rather than evasive -- which is the point of counting what a
 * protocol demands instead of what our own tests happen to send.
 *
 * Aliasing: nothing here aliases anything. Every buffer is its own GEM allocation (or its
 * own Mesa allocation) -- a heap's too: a heap here hands out allocations of their own, it
 * does not sub-allocate one block -- and -makeAliasable does nothing, so "does this overlap
 * that" is NO for every pair, for certain.
 *
 * Completion: this driver's -commit runs the recorded work and -waitUntilCompleted fences
 * it, and nothing hands a resource back to a caller before the submission it was part of
 * has been made. There is no per-resource completion to wait for, so YES and a return are
 * the honest pair -- and if a second ring ever appears, these two are where it has to be
 * answered again.
 */
- (BOOL)doesAliasResource:(id)resource { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)isComplete        { return YES; }
- (void)waitUntilComplete { }
- (BOOL)isPurgeable       { return NO; }
/* Protected (DRM) memory is a kernel capability this port does not have; zero is "none of
 * the protection options", which is what this memory has. */
- (NSUInteger)protectionOptions { return 0; }
/* The options before the device filtered them: the device filters nothing, so this is the
 * same answer -resourceOptions gives. */
- (NSUInteger)unfilteredResourceOptions { return [self resourceOptions]; }
/* Whose allocation this is for the kernel's accounting. We do not tell the kernel, so the
 * only true answer is this process, and a setter that remembers what it was told. */
- (int)responsibleProcess
{
	return _responsibleProcess != 0 ? _responsibleProcess : getpid();
}
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }
/*
 * A texture laid over this buffer's memory. Textures exist now -- the comment here used to say
 * they did not -- but the contract still has no call that lays one over a buffer we already own,
 * so this is nil with a reason rather than nil with a stale excuse.
 */
- (id)newTextureWithDescriptor:(id)descriptor offset:(NSUInteger)offset
		   bytesPerRow:(NSUInteger)bytesPerRow
{
	/* (12-09, W9 A3.2) metal_nocopy=1, over a no-copy buffer: a texture standing for the caller's texels at `offset`,
	 * kept in step with them as the buffer is (AliothMirror) -- Core Image's -render:toBitmap: destination */
	if (_caller != NULL) {
		return alioth_mirror_texture(_owner, descriptor, (char *)_caller, _length, offset, bytesPerRow, self, nil);
	}
	(void)descriptor; (void)offset; (void)bytesPerRow;
	RW_ONCE("aliothmetal: a texture over a buffer was asked for; the contract lays a texture "
		"over an IOSurface and over memory of its own, but not over a buffer this driver "
		"already holds (metal_nocopy=1: over a no-copy buffer only)\n");
	return nil;
}

- (id)newLinearTextureWithDescriptor:(id)descriptor offset:(NSUInteger)offset
			 bytesPerRow:(NSUInteger)bytesPerRow
		       bytesPerImage:(NSUInteger)bytesPerImage
{
	(void)bytesPerImage;
	return [self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers { }

@end

/*
 * (the K40's) A texture object this driver did not make answers no compiler-library texture, and the draw that binds
 * it is refused by name ("reads texture 0 and 0 textures were bound") instead of the process dying of an
 * unrecognized selector. SpriteKit is how it happens: in a process whose SKViews began with OpenGL ES, an SKRenderer
 * on this device was handed SpriteKit's GL-backed texture (System Check, 2026-11-09: -[EAGLContext mesaTexture]).
 */
@interface NSObject (AliothMetalForeign)
- (struct rwa_texture *)mesaTexture;
@end

@implementation NSObject (AliothMetalForeign)
- (struct rwa_texture *)mesaTexture
{
	RW_ONCE("a %s was bound where a texture of this driver belongs; it is taken as nothing bound\n",
		object_getClassName(self));
	return NULL;
}
@end

/* (the K40's) The IOSurface calls a shadow texture needs, by name: this library links no IOSurface.framework (as
 * alioth_drawable.m takes IOSurfaceGetID). A surface with no planes answers through the plain calls only. */
static struct {
	int (*lock)(void *, uint32_t, uint32_t *);
	int (*unlock)(void *, uint32_t, uint32_t *);
	size_t (*planes)(void *);
	void *(*base)(void *);
	size_t (*row)(void *), (*width)(void *), (*height)(void *);
	void *(*plane_base)(void *, size_t);
	size_t (*plane_row)(void *, size_t), (*plane_width)(void *, size_t), (*plane_height)(void *, size_t);
} alioth_surface;
static unsigned alioth_shadows;   /* shadow textures alive (__atomic_*): none, and a command buffer looks for none */

static BOOL
alioth_surface_calls(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		*(void **)&alioth_surface.lock = dlsym(RTLD_DEFAULT, "IOSurfaceLock");
		*(void **)&alioth_surface.unlock = dlsym(RTLD_DEFAULT, "IOSurfaceUnlock");
		*(void **)&alioth_surface.planes = dlsym(RTLD_DEFAULT, "IOSurfaceGetPlaneCount");
		*(void **)&alioth_surface.base = dlsym(RTLD_DEFAULT, "IOSurfaceGetBaseAddress");
		*(void **)&alioth_surface.row = dlsym(RTLD_DEFAULT, "IOSurfaceGetBytesPerRow");
		*(void **)&alioth_surface.width = dlsym(RTLD_DEFAULT, "IOSurfaceGetWidth");
		*(void **)&alioth_surface.height = dlsym(RTLD_DEFAULT, "IOSurfaceGetHeight");
		*(void **)&alioth_surface.plane_base = dlsym(RTLD_DEFAULT, "IOSurfaceGetBaseAddressOfPlane");
		*(void **)&alioth_surface.plane_row = dlsym(RTLD_DEFAULT, "IOSurfaceGetBytesPerRowOfPlane");
		*(void **)&alioth_surface.plane_width = dlsym(RTLD_DEFAULT, "IOSurfaceGetWidthOfPlane");
		*(void **)&alioth_surface.plane_height = dlsym(RTLD_DEFAULT, "IOSurfaceGetHeightOfPlane");
	});
	return alioth_surface.lock != NULL && alioth_surface.unlock != NULL && alioth_surface.planes != NULL &&
	    alioth_surface.base != NULL && alioth_surface.row != NULL && alioth_surface.width != NULL &&
	    alioth_surface.height != NULL && alioth_surface.plane_base != NULL && alioth_surface.plane_row != NULL &&
	    alioth_surface.plane_width != NULL && alioth_surface.plane_height != NULL;
}

/*
 * (the K40's, 11-16) metal_drawable_peek=1: once the GPU is done with a command buffer that drew or blitted into an
 * IOSurface (a drawable), what the surface's memory holds then -- 64 points of a grid, how many are not black, how
 * many have no opacity, and its centre -- one line every 2 s a process at most (the first 4 at once). Flutter's
 * screen stayed black whenever its drawable was resolved in the tiles (rounds b9, b10, b14, b15: straight in, by the
 * 2D engine, by a draw) while its own read-back checks passed. This says whether the picture is in the surface after
 * the GPU -- then the window server shows it wrong or reads it too early -- or is not, and the driver wrote it wrong.
 * Off by default: it reads the surface's memory on the completion queue.
 */
static BOOL
alioth_peek_on(void)
{
	static dispatch_once_t once;
	static BOOL on;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "metal_drawable_peek=1") != NULL) {
			on = alioth_surface_calls();
			rw_print("metal_drawable_peek=1: %s\n", on ? "an IOSurface drawn into is read back after the GPU (a test)" :
			    "no IOSurface calls found; nothing is read back");
		}
	});
	return on;
}

static BOOL alioth_surface_plane(void *surface, NSUInteger plane, uint8_t **base, size_t *row, size_t *width,
				 size_t *height);

static uint64_t alioth_peek_last;
static unsigned alioth_peek_told;

/* whether the next peek prints (one line every 2 s a process, the first 4 at once) -- the facts are read only then */
static BOOL
alioth_peek_due(void)
{
	static mach_timebase_info_data_t tb;
	uint64_t now = mach_absolute_time(), then = __atomic_load_n(&alioth_peek_last, __ATOMIC_RELAXED);

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return __atomic_load_n(&alioth_peek_told, __ATOMIC_RELAXED) < 4 || (now - then) * tb.numer / tb.denom >= 2000000000ull;
}

static void
alioth_peek(void *surface, id texture, unsigned passes, unsigned tiled, NSString *census)
{
#define last alioth_peek_last
#define told alioth_peek_told
	uint64_t now = mach_absolute_time(), then = __atomic_load_n(&last, __ATOMIC_RELAXED);
	static mach_timebase_info_data_t tb;
	uint8_t *base;
	size_t row, width, height;
	unsigned lit = 0, clear = 0;
	uint8_t c[4] = { 0, 0, 0, 0 };

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	if (__atomic_load_n(&told, __ATOMIC_RELAXED) >= 4 && (now - then) * tb.numer / tb.denom < 2000000000ull) {
		return;
	}
	if (!__atomic_compare_exchange_n(&last, &then, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		return;         /* (another thread's line this time) */
	}
	__atomic_fetch_add(&told, 1, __ATOMIC_RELAXED);
	(void)alioth_surface.lock(surface, 1 /* kIOSurfaceLockReadOnly */, NULL);
	if (alioth_surface.planes(surface) != 0 || !alioth_surface_plane(surface, 0, &base, &row, &width, &height) ||
	    row < width * 4) {
		(void)alioth_surface.unlock(surface, 1, NULL);
		rw_print("peek: an IOSurface that is not one plane of 4-byte pixels\n");
		return;
	}
	for (unsigned gy = 0; gy < 8; gy++) {
		for (unsigned gx = 0; gx < 8; gx++) {
			const uint8_t *px = base + row * ((2 * gy + 1) * height / 16) + 4 * ((2 * gx + 1) * width / 16);

			lit += (px[0] | px[1] | px[2]) != 0;
			clear += px[3] == 0;
		}
	}
	memcpy(c, base + row * (height / 2) + 4 * (width / 2), 4);
	/* and every second pixel of every second row: how many are not transparent and how many not black -- the 64
	 * points miss sparse content (a frame of small circles), which left round b26 unreadable */
	size_t opaque = 0, coloured = 0, looked = 0;

	for (size_t y = 0; y < height; y += 2) {
		const uint8_t *r = base + row * y;

		for (size_t x = 0; x < width; x += 2, looked++) {
			const uint8_t *px = r + 4 * x;

			opaque += px[3] != 0;
			coloured += (px[0] | px[1] | px[2]) != 0;
		}
	}
	(void)alioth_surface.unlock(surface, 1, NULL);
	/* the same centre through the GPU driver's own read (what an application's -getBytes: sees): if this has the picture
	 * and the memory above has not, the processor's view of the surface is stale, not the drawing */
	uint8_t g[4] = { 0, 0, 0, 0 };
	BOOL read = NO;

	if ([texture isKindOfClass:[AliothMetalTexture class]] && [texture width] == width && [texture height] == height) {
		[texture getBytes:g bytesPerRow:4 fromRegion:MTLRegionMake2D(width / 2, height / 2, 1, 1) mipmapLevel:0];
		read = YES;
	}
	rw_print("peek: after the GPU, an IOSurface of %zux%zu (%u passes into it, %u resolved in the tiles): of 64 "
	    "points in its memory %u not black, %u with opacity 0; the centre B G R A %u %u %u %u in memory, %s %u %u %u %u\n",
	    width, height, passes, tiled, lit, clear, c[0], c[1], c[2], c[3], read ? "through the driver" : "(not read through "
	    "the driver)", g[0], g[1], g[2], g[3]);
	rw_print("peek:   a quarter of its pixels looked at (%zu): %zu not transparent (%.1f%%), %zu not black (%.1f%%)\n", looked,
	    opaque, looked ? 100.0 * opaque / looked : 0.0, coloured, looked ? 100.0 * coloured / looked : 0.0);
	if ([census length] != 0) {
		rw_print("peek:   its draws by pipeline label: %s\n", [census UTF8String]);
	}
#undef last
#undef told
}

/*
 * (the K40's, 11-16) metal_present_after_gpu=1 (a test road): a buffer's scheduled handlers -- a present is one -- are
 * delivered once the GPU has finished it, not once it is submitted. The GPU's one ring puts a frame before the window
 * server's reading of it, but not before the display's own reading of a surface it was handed as a layer (the kernel's
 * framebuffer takes an application's surface straight into a layer: "swap N layer 0: surface ... 1125x2436"). If
 * Flutter's black screen is a present that came too early for that, this draws it.
 */
static BOOL
alioth_present_after_gpu(void)
{
	static dispatch_once_t once;
	static BOOL on;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "metal_present_after_gpu=1") != NULL) {
			on = YES;
			rw_print("metal_present_after_gpu=1: scheduled handlers (presents) once the GPU is done (a test road)\n");
		}
	});
	return on;
}

@implementation AliothMetalTexture

+ (void)load
{
	/* MTLTexture is what an application sees. MTLTextureImplementation is what Metal
	 * itself checks: -[MTLRenderPassColorAttachmentDescriptorInternal setTexture:]
	 * (0x181a350a0) asks conformsToProtocol: for it and reports "texture is not a
	 * MTLTextureImplementation." Only the conformance is tested on that path -- nothing
	 * sends its 68 members -- so declaring it is honest and is what lets a texture of ours
	 * be a render target at all. */
	const char *names[] = { "MTLTexture", "MTLTextureImplementation" };

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		Protocol *p = objc_getProtocol(names[i]);

		if (p == NULL) {
			continue;
		}
		if (!class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
			rw_print("class_addProtocol(%s) refused\n", names[i]);
		}
	}
}

- (instancetype)initWithAliothDevice:(AliothMetalDevice *)device
			      texture:(struct rwa_texture *)texture
				shape:(const struct rwa_texture_shape *)shape
{
	self = [super init];
	if (self == nil) {
		mesa.texture_destroy(texture);
		return nil;
	}
	_owner = device;
	_texture = texture;
	_shape = *shape;
	return self;
}

- (id)aliothSamplesIn { return _samplesIn; }

- (void)aliothSetSamplesIn:(id)texture
{
	if (texture != _samplesIn) {
		[texture retain];
		[_samplesIn release];
		_samplesIn = texture;
	}
}

- (void)dealloc
{
	[_samplesIn release];
	_samplesIn = nil;
	/* (2026-12-22, issue #11) metal_memoryless_pool=1: a memoryless texture that is nothing but its memory gives it back
	 * to the pool for the next one of its shape (alioth_mlpool_put says why that is safe), before anything goes */
	BOOL poolable = _lazy && _texture != NULL && _attachmentViews == nil && _parent == nil && !_imported &&
	    !_swizzled && _shadowSurface == NULL && _peekSurface == NULL && _ycbcrSurface == NULL && _mirrorBytes == NULL &&
	    _mirrorBuffer == nil && _heap == nil && alioth_mlpool_on();

	/* (12-09, metal_nocopy=1) out of its no-copy buffer's set before anything of it goes: another thread's command buffer
	 * may be looking through that set (alioth_mirror_settle) */
	[_mirrorBuffer aliothMirrorRemove:self];
	if (_mirrorBytes != NULL) {
		alioth_arg_forget_mirror(self);         /* (12-10, W10 P4.3: and out of every argument buffer's set) */
	}
	[_attachmentViews release];
	/* (2026-12-10, W10 P7.1) its bytes out of the device's count, and back to its heap (metal_honest_caps=1) */
	__atomic_fetch_sub(&alioth_allocated[1], _accounted, __ATOMIC_RELAXED);
	if (_heap != nil) {
		[_heap aliothGiveBack:_heapBytes];
		[_heap release];
	}
	if (_texture != NULL && !(poolable && alioth_mlpool_put([_owner mesaDevice], _texture, &_shape, _lazyTileOnly))) {
		mesa.texture_destroy(_texture);
	}
	[_parent release];
	if (_shadowSurface != NULL) {
		CFRelease(_shadowSurface);
		__atomic_fetch_sub(&alioth_shadows, 1, __ATOMIC_RELAXED);
	}
	if (_peekSurface != NULL) {
		CFRelease(_peekSurface);
	}
	if (_ycbcrSurface != NULL) {
		CFRelease(_ycbcrSurface);
		__atomic_fetch_sub(&alioth_ycbcr_live, 1, __ATOMIC_RELAXED);
	}
	if (_mirrorBytes != NULL) {
		/* (12-09, metal_nocopy=1) the buffer let go of (out of its set first thing, above), or its own pages to their
		 * deallocator */
		if (_mirrorBuffer != nil) {
			[_mirrorBuffer release];
		} else if (_mirrorFree != NULL) {
			_mirrorFree(_mirrorBytes - _mirrorOffset, _mirrorLength);
		}
		[_mirrorFree release];
		__atomic_fetch_sub(&alioth_mirrors, 1, __ATOMIC_RELAXED);
	}
	[super dealloc];
}

/* (12-09, W9 A3.2) metal_nocopy=1: the GPU's copy of caller memory (AliothMirror), filled at the first command buffer
 * that uses it */
- (void)aliothMirrorBytes:(char *)bytes row:(NSUInteger)row texel:(NSUInteger)texel buffer:(id)buffer
		   offset:(NSUInteger)offset length:(NSUInteger)length deallocator:(void (^)(void *, NSUInteger))deallocator
{
	_mirrorBytes = bytes;
	_mirrorRow = row;
	_mirrorTexel = texel;
	_mirrorOffset = offset;
	_mirrorLength = length;
	_mirrorBuffer = [buffer retain];
	_mirrorFree = [deallocator copy];
	[buffer aliothMirrorAdd:self];
	__atomic_fetch_add(&alioth_mirrors, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&alioth_mirror_counts[1], 1, __ATOMIC_RELAXED);     /* (W10 P0.3) */
	RW_AGAIN("metal_nocopy=1: a %lux%lu texture of pixel format %lu over %s (rows of %lu bytes) is mirrored\n",
		 (unsigned long)_shape.width, (unsigned long)_shape.height, (unsigned long)_shape.pixel_format,
		 buffer != nil ? "a no-copy buffer" : "the caller's pages", (unsigned long)row);
}

- (AliothMetalTexture *)aliothMirrorRoot
{
	AliothMetalTexture *t = self;

	while (t->_mirrorBytes == NULL && t->_parent != nil && [t->_parent isKindOfClass:[AliothMetalTexture class]]) {
		t = t->_parent;
	}
	return t->_mirrorBytes != NULL ? t : nil;
}

- (id)aliothMirrorBuffer          { return _mirrorBuffer; }
- (uint64_t *)aliothMirrorSerials { return _mirrorSerial; }

/* (under alioth_mirror_lock) the caller's texels into the GPU's copy -- the library orders the write after the GPU's
 * earlier use of the texture (a staging copy when it is busy) */
- (void)aliothMirrorUpload
{
	char why[256] = { 0 };
	const unsigned origin[3] = { 0, 0, 0 }, size[3] = { _shape.width, MAX(_shape.height, 1u), 1 };

	if (_mirrorBytes != NULL && mesa.texture_write([self mesaTexture], 0, 0, origin, size, _mirrorBytes, _mirrorRow, why,
	    sizeof(why)) != 0) {
		RW_AGAIN("metal_nocopy: a mirrored texture was not filled from the caller's memory: %s\n", why);
	} else if (_mirrorBytes != NULL) {
		alioth_mirror_count(2, (uint64_t)size[0] * _mirrorTexel * size[1]);
	}
}

/* (under alioth_mirror_lock) the GPU's copy into the caller's texels -- the library's read waits for the GPU's writes */
- (void)aliothMirrorCopyBack:(BOOL)wait
{
	char why[256] = { 0 };
	const unsigned origin[3] = { 0, 0, 0 }, size[3] = { _shape.width, MAX(_shape.height, 1u), 1 };

	(void)wait;
	if (_mirrorBytes != NULL && mesa.texture_read([self mesaTexture], 0, 0, origin, size, _mirrorBytes, _mirrorRow, why,
	    sizeof(why)) != 0) {
		RW_AGAIN("metal_nocopy: a mirrored texture was not written back into the caller's memory: %s\n", why);
	} else if (_mirrorBytes != NULL) {
		alioth_mirror_count(4, (uint64_t)size[0] * _mirrorTexel * size[1]);
	}
}

/* (12-10, W10 P4.2) a blit between this texture and its no-copy buffer's GPU copy, by the processor's road
 * (-runBlit:): the buffer's own GPU work waited for -- everything on it before it is written, its writes before it is
 * read -- and the texture's by the library's read (which waits for its writes) or write (ordered after its use) */
- (BOOL)aliothMirrorSync:(BOOL)into
{
	char why[256] = { 0 };
	const unsigned origin[3] = { 0, 0, 0 }, size[3] = { _shape.width, MAX(_shape.height, 1u), 1 };
	AliothMetalBuffer *b = _mirrorBuffer;
	struct rwa_buffer *mb = [b mesaBuffer];
	char *there = (char *)[b aliothGPUContents];
	int rc;

	if (_mirrorBytes == NULL || mb == NULL || there == NULL) {
		return NO;
	}
	there += _mirrorOffset;
	if (mesa.buffer_wait != NULL && mesa.buffer_wait(mb, into ? 1 : 0, why, sizeof(why)) != 0) {
		RW_AGAIN("metal_nocopy: a no-copy buffer's GPU work could not be waited for (%s); its texture kept in step "
			 "anyway\n", why);
		why[0] = 0;
	}
	rc = into ? mesa.texture_read([self mesaTexture], 0, 0, origin, size, there, _mirrorRow, why, sizeof(why)) :
	    mesa.texture_write([self mesaTexture], 0, 0, origin, size, there, _mirrorRow, why, sizeof(why));
	if (rc != 0) {
		RW_AGAIN("metal_nocopy: a texture over a no-copy buffer was not kept in step with the buffer's GPU copy (%s): "
			 "%s\n", into ? "its texels into the buffer's" : "the buffer's into its texels", why);
		return NO;
	}
	return YES;
}

/*
 * (2026-12-07, R-9 G3) The copy of a 4:2:0 surface (-[AliothMetalDevice aliothYCbCrTextureFor:...] says why there is one):
 * converted now; the surface kept, so that -aliothYCbCrUpdate converts it again when its seed moves.
 */
- (BOOL)aliothYCbCrSurface:(void *)surface matrix:(int)matrix full:(BOOL)full
{
	if (surface == NULL || _ycbcrSurface != NULL || _shape.pixel_format != MTLPixelFormatRGBA8Unorm ||
	    _shape.mip_levels > 1 || _shape.type != MTLTextureType2D || !alioth_ycbcr_calls()) {
		return NO;
	}
	_ycbcrSurface = (void *)CFRetain(surface);
	_ycbcrMatrix = matrix;
	_ycbcrFull = full;
	_ycbcrSeed = alioth_ycbcr_io.seed(surface) + 1;  /* (not the surface's seed: the first update converts) */
	_askedFormat = ALIOTH_YCBCR8_420_2P;
	__atomic_fetch_add(&alioth_ycbcr_live, 1, __ATOMIC_RELAXED);
	return [self aliothYCbCrUpdate];
}

- (void)aliothSetAskedFormat:(NSUInteger)format { _askedFormat = format; }

/*
 * Converted again if the surface's seed has moved since the last conversion (a view asks its parent). In strips of at most
 * 1 MB of RGBA8 through -replaceRegion: -- a whole 1080x2400 frame would be 10 MB of the process's memory for each
 * conversion -- under a read-only lock of the surface, whose seed the lock reports.
 */
- (BOOL)aliothYCbCrUpdate
{
	BOOL done = NO;

	if (_ycbcrSurface == NULL) {
		if ([_parent isKindOfClass:[AliothMetalTexture class]]) {
			return [(AliothMetalTexture *)_parent aliothYCbCrUpdate];
		}
		return YES;
	}
	if (alioth_ycbcr_io.seed(_ycbcrSurface) == __atomic_load_n(&_ycbcrSeed, __ATOMIC_RELAXED)) {
		return YES;
	}
	@synchronized (self) {
		void *s = _ycbcrSurface;
		uint32_t seed = 0;
		const unsigned w = _shape.width, h = _shape.height;
		const unsigned strip = MAX(1u, MIN(h, (1u << 20) / (w * 4u)));
		uint8_t *rows;

		if (alioth_ycbcr_io.seed(s) == _ycbcrSeed) {
			return YES;     /* (another thread converted it meanwhile) */
		}
		if ((rows = hm_malloc(9352, (size_t)strip * w * 4)) == NULL) {
			RW_AGAIN("a YCbCr surface's RGBA8 copy: no memory for %u rows of %u pixels; the copy keeps what it had\n",
				 strip, w);
			return NO;
		}
		if (alioth_ycbcr_io.lock(s, 1 /* kIOSurfaceLockReadOnly */, &seed) != 0) {
			hm_free(rows);
			RW_AGAIN("a YCbCr surface's RGBA8 copy: the surface could not be locked; the copy keeps what it had\n");
			return NO;
		}
		const uint8_t *luma = alioth_ycbcr_io.plane_base(s, 0), *chroma = alioth_ycbcr_io.plane_base(s, 1);
		const size_t lrow = alioth_ycbcr_io.plane_row(s, 0), crow = alioth_ycbcr_io.plane_row(s, 1);
		const size_t cw = alioth_ycbcr_io.plane_width(s, 1), ch = alioth_ycbcr_io.plane_height(s, 1);

		if (luma != NULL && chroma != NULL && cw != 0 && ch != 0 && lrow >= w && crow >= MIN(cw, (size_t)(w + 1) / 2) * 2) {
			uint64_t began = alioth_stats_on ? mach_absolute_time() : 0, frame_began = mach_absolute_time();

			for (unsigned y = 0; y < h; y += strip) {
				const unsigned n = MIN(strip, h - y);

				alioth_ycbcr_convert(luma, lrow, chroma, crow, cw, ch, w, y, n, _ycbcrMatrix, _ycbcrFull, rows);
				[self replaceRegion:MTLRegionMake2D(0, y, w, n) mipmapLevel:0 withBytes:rows bytesPerRow:(NSUInteger)w * 4];
			}
			__atomic_store_n(&_ycbcrSeed, seed, __ATOMIC_RELAXED);
			done = YES;
			alioth_frame_count(FC_YCBCR, 1);        /* (2026-12-13, S2.4: ca_frames=1's long-frame line) */
			alioth_frame_count(FC_YCBCR_T, mach_absolute_time() - frame_began);
			if (began != 0) {
				/* (2026-12-12, S2.0 d) the conversion and its time, for the "stats: ca:" line */
				alioth_ca_count(CA_YCBCR, 1);
				alioth_ca_count(CA_YCBCR_PIXELS, (uint64_t)w * h);
				alioth_ca_count(CA_YCBCR_T, mach_absolute_time() - began);
			}
		} else {
			RW_AGAIN("a YCbCr surface's RGBA8 copy: its planes have no address or rows too short; the copy keeps what it "
				 "had\n");
		}
		(void)alioth_ycbcr_io.unlock(s, 1, NULL);
		hm_free(rows);
	}
	return done;
}

/* (the K40's) the surface's plane as memory: its base, rows and size, or NO (locked by the caller) */
static BOOL
alioth_surface_plane(void *surface, NSUInteger plane, uint8_t **base, size_t *row, size_t *width, size_t *height)
{
	if (alioth_surface.planes(surface) == 0) {
		*base = alioth_surface.base(surface);
		*row = alioth_surface.row(surface);
		*width = alioth_surface.width(surface);
		*height = alioth_surface.height(surface);
	} else {
		*base = alioth_surface.plane_base(surface, plane);
		*row = alioth_surface.plane_row(surface, plane);
		*width = alioth_surface.plane_width(surface, plane);
		*height = alioth_surface.plane_height(surface, plane);
	}
	return *base != NULL && *row != 0 && *width != 0 && *height != 0;
}

- (BOOL)aliothShadowSurface:(void *)surface plane:(NSUInteger)plane
{
	uint8_t *base;
	size_t row, width, height;
	BOOL ok;

	if (!alioth_surface_calls() || surface == NULL || _shape.mip_levels > 1 || _shape.type != MTLTextureType2D) {
		return NO;
	}
	(void)alioth_surface.lock(surface, 1 /* kIOSurfaceLockReadOnly */, NULL);
	ok = alioth_surface_plane(surface, plane, &base, &row, &width, &height) && width >= _shape.width &&
	    height >= _shape.height;
	if (ok) {
		[self replaceRegion:MTLRegionMake2D(0, 0, _shape.width, _shape.height) mipmapLevel:0 withBytes:base
			bytesPerRow:row];
	}
	(void)alioth_surface.unlock(surface, 1, NULL);
	if (!ok) {
		return NO;
	}
	_shadowSurface = (void *)CFRetain(surface);
	_shadowPlane = plane;
	__atomic_fetch_add(&alioth_shadows, 1, __ATOMIC_RELAXED);
	return YES;
}

- (AliothMetalTexture *)aliothShadowRoot
{
	AliothMetalTexture *t = self;

	while (t->_shadowSurface == NULL && t->_parent != nil && [t->_parent isKindOfClass:[AliothMetalTexture class]]) {
		t = t->_parent;
	}
	return t->_shadowSurface != NULL ? t : nil;
}

- (void)aliothShadowWriteBack
{
	uint8_t *base;
	size_t row, width, height;

	if (_shadowSurface == NULL) {
		return;
	}
	(void)alioth_surface.lock(_shadowSurface, 0, NULL);
	if (alioth_surface_plane(_shadowSurface, _shadowPlane, &base, &row, &width, &height)) {
		[self getBytes:base bytesPerRow:row fromRegion:MTLRegionMake2D(0, 0, _shape.width, _shape.height)
		    mipmapLevel:0];
	}
	(void)alioth_surface.unlock(_shadowSurface, 0, NULL);
}

/* (the K40's, 11-16) a memoryless texture's memory, made here at its first real use (-newTextureWithDescriptor:) */
- (void)aliothSetLazy { _lazy = YES; }
- (void)aliothNoTileOnly { _noTileOnly = YES; }

/* (the K40's, 11-17) boot-arg metal_tile_depth=0: a memoryless multisample depth/stencil texture gets all its samples
 * in memory, as before.
 * (2026-12-22, issue #11) metal_ds_real=1 is the same under the name the issue's notes use: a real N-sample texture
 * (texture_create of the shape as asked) instead of a one-sample one used as N samples only in the tiles. Such a
 * texture has nowhere to keep its samples -- nor its separate stencil plane -- when freedreno ends the pass's batch
 * partway and starts another (System Check metal.stencil.levels' cut ways); other Metal layers give memoryless
 * attachments real memory, or store and load them at any split. Colour stays resolved in the tiles.
 * (2026-12-23) THE DEFAULT: System Check 47's metal.stencil.levels passed with it on the phone (owner: a fix the phone
 * proved is the default). Boot-arg metal_ds_real=0: the one-sample tile-only texture again, as from 11-17 to 12-23;
 * metal_tile_depth=0 asks for the default and changes nothing now. */
static BOOL
alioth_tile_depth_on(void)
{
	static dispatch_once_t once;
	static BOOL on = NO;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
			return;
		}
		if (bootarg_off(args, "metal_ds_real") && strstr(args, "metal_tile_depth=0") == NULL) {
			on = YES;
			rw_print("metal_ds_real=0: a memoryless multisample depth/stencil texture is one sample used "
			    "as all its samples in the tiles only, as before 12-23\n");
		}
	});
	return on;
}
- (void)aliothSetImported { _imported = YES; }
- (BOOL)aliothImported { return _imported || (_parent != nil && [_parent aliothImported]); }
- (void)aliothSetImportedSurface:(void *)surface
{
	_imported = YES;
	if (surface != NULL && _peekSurface == NULL && alioth_peek_on()) {
		_peekSurface = (void *)CFRetain(surface);
	}
}
- (void *)aliothPeekSurface
{
	if (_peekSurface != NULL) {
		return _peekSurface;
	}
	return [_parent isKindOfClass:[AliothMetalTexture class]] ? [(AliothMetalTexture *)_parent aliothPeekSurface] : NULL;
}

- (struct rwa_texture *)mesaTexture
{
	struct rwa_texture *t = __atomic_load_n(&_texture, __ATOMIC_ACQUIRE);

	if (t == NULL && _lazy) {
		@synchronized (self) {
			if ((t = _texture) == NULL) {
				char why[256] = { 0 };

				/*
				 * (the K40's, 11-17) A MEMORYLESS MULTISAMPLE DEPTH/STENCIL texture with one sample of memory: its
				 * samples live in the GPU's tiles only (the library renders it through a surface of the pass's
				 * samples, as Metal's tile GPUs keep a memoryless attachment), and nothing may load, store or read
				 * it. Flutter's Impeller makes a full-screen 4x Depth32Float_Stencil8 one: 55 MB from the kernel,
				 * ~60 ms at every launch (b46), 13.7 MB this way. Not when a pass resolves its depth
				 * (-aliothNoTileOnly). metal_tile_depth=0: as before. The library makes any other shape as asked.
				 * (2026-12-23: only with metal_ds_real=0 now -- alioth_tile_depth_on)
				 */
				BOOL tile = !_noTileOnly && mesa.texture_create_tile_only != NULL && alioth_tile_depth_on();
				/* (2026-12-22, issue #11) metal_memoryless_pool=1: the memory of one of its shape that went, if kept */
				BOOL pooled = (t = alioth_mlpool_on() ? alioth_mlpool_take([_owner mesaDevice], &_shape, tile) : NULL) != NULL;

				if (t == NULL) {
					t = tile ? mesa.texture_create_tile_only([_owner mesaDevice], &_shape, why, sizeof(why))
						 : mesa.texture_create([_owner mesaDevice], &_shape, why, sizeof(why));
				}
				if (t == NULL) {
					RW_AGAIN("a memoryless texture's memory, made at its first use: %s\n", why);
				} else {
					_lazyTileOnly = tile;
					__atomic_store_n(&_texture, t, __ATOMIC_RELEASE);
					__atomic_fetch_add(&alioth_memoryless_counts[1], 1, __ATOMIC_RELAXED);
					/* (2026-12-12, S2.0 d) and its memory, for the "stats: ca:" line -- (12-22) new memory only: what
					 * the pool gave is counted there (alioth_mlpool_totals) */
					if (!pooled) {
						__atomic_fetch_add(&alioth_memoryless_bytes, alioth_shape_bytes(&_shape), __ATOMIC_RELAXED);
					}
					[self aliothAccount];   /* (2026-12-10, W10 P7.1: its memory exists from now) */
				}
			}
		}
	}
	return t;
}

/* (2026-12-10, W11 A2) metal_draw_lean=1: -runDraw:'s read of a texture's rwa_texture -- for this class (no subclass)
 * the ivar -mesaTexture loads, once it is set (set once: at -init, or a memoryless one's at its first use, which is
 * -mesaTexture's own work); a texture whose memory is still to be made, and any other object, get the message */
static struct rwa_texture *
alioth_rwa_texture(id t)
{
	static Class cls;

	if (cls == Nil) {
		cls = [AliothMetalTexture class];
	}
	if (t != nil && object_getClass(t) == cls) {
		struct rwa_texture *r = __atomic_load_n(&((AliothMetalTexture *)t)->_texture, __ATOMIC_ACQUIRE);

		if (r != NULL) {
			return r;
		}
	}
	return [t mesaTexture];
}

- (id)device                       { return _owner; }
- (NSUInteger)width                { return _shape.width; }
- (NSUInteger)height               { return _shape.height; }
- (NSUInteger)depth                { return _shape.depth; }
- (NSUInteger)mipmapLevelCount     { return _shape.mip_levels; }
- (NSUInteger)arrayLength          { return _shape.array_length; }
- (NSUInteger)sampleCount          { return _shape.sample_count; }
/* (2026-12-07) the format asked for when the texture holds another (500's RGBA8 copy: what CA asked, as upstream answers) */
- (NSUInteger)pixelFormat          { return _askedFormat != 0 ? _askedFormat : _shape.pixel_format; }
- (NSUInteger)textureType          { return _shape.type; }
- (NSUInteger)usage                { return _shape.usage; }
- (BOOL)isFramebufferOnly          { return NO; }
- (BOOL)allowGPUOptimizedContents  { return NO; }
- (id)parentTexture                { return _parent; }
- (NSUInteger)parentRelativeLevel  { return _parentLevel; }
- (NSUInteger)parentRelativeSlice  { return _parentSlice; }
/* (12-09, metal_nocopy=1) a texture over a no-copy buffer says which, where and in rows of what length */
- (id)buffer                       { return _mirrorBuffer; }
- (NSUInteger)bufferOffset         { return _mirrorBuffer != nil ? _mirrorOffset : 0; }
- (NSUInteger)bufferBytesPerRow    { return _mirrorBuffer != nil ? _mirrorRow : 0; }
- (id)iosurface                    { return nil; }
- (NSUInteger)iosurfacePlane       { return 0; }
/* MTLStorageModeShared, except for a multisample texture, which Metal does not allow to be
 * one: "MTLTextureDescriptor: Multisample textures cannot be allocated with
 * MTLStorageModeShared on this device" is Metal's own sentence, in the framework's own
 * __cstring and not in the validation layer. Answering Private for one is not bookkeeping
 * -- Shared is what makes -replaceRegion: and -getBytes: legal, and those are exactly the
 * two calls the compiler library refuses on a multisample texture (and refuses because
 * neither side can give the samples of a texel a defined order through a map). So the
 * storage mode this reports and the calls that work on it say the same thing. */
- (NSUInteger)storageMode
{
	return _shape.sample_count > 1 ? 2 : 0;   /* MTLStorageModePrivate : Shared */
}
- (NSUInteger)cpuCacheMode         { return 1; }
- (NSUInteger)resourceOptions      { return 0; }
- (NSUInteger)hazardTrackingMode   { return 0; }
/* (2026-12-10, W10 P7.1) metal_honest_caps=1: the estimate alioth_allocated counts for it (0 for a view, a texture over
 * an IOSurface, a memoryless one not yet given memory); off: 0, not accounted for, as before */
- (NSUInteger)allocatedSize        { return alioth_honest_caps() ? (NSUInteger)_accounted : 0; }
- (void)aliothAccount
{
	if (_accounted == 0 && _texture != NULL) {
		_accounted = alioth_shape_bytes(&_shape);
		__atomic_fetch_add(&alioth_allocated[1], _accounted, __ATOMIC_RELAXED);
	}
}
- (void)aliothSetHeap:(id)heap bytes:(uint64_t)bytes
{
	_heap = [heap retain];
	_heapBytes = bytes;
}
/* MTLPurgeableStateNonVolatile, for the reason written over the buffer's own: a texture of
 * the compiler library's is held until it is destroyed, so there is no volatile state to
 * report and zero was not a state at all. */
- (NSUInteger)setPurgeableState:(NSUInteger)state { (void)state; return 2; }
- (id)heap                         { return _heap; }   /* (W10 P7.1: set only with metal_honest_caps=1) */
- (NSUInteger)heapOffset           { return 0; }
- (BOOL)isAliasable                { return NO; }
- (void)makeAliasable              { }

/*
 * (the K40's) A PVRTC level: no Adreno samples PVRTC, so the library stores the texture as RGBA8 (air_metal.c's table)
 * and the blocks are decoded here by the GL library's decoder (pvrtc.h) -- the whole level at once, because PVRTC1's
 * texels take colour from the neighbouring blocks too, and Metal writes a PVRTC level only whole. A level smaller than
 * a block grid (8x8 texels, 16x8 at 2 bits) comes as that grid and its top-left corner is kept.
 */
- (void)aliothWritePVRTC:(const void *)bytes level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
{
	NSUInteger format = _shape.pixel_format;
	int two = format == MTLPixelFormatPVRTC_RGB_2BPP || format == MTLPixelFormatPVRTC_RGB_2BPP_sRGB ||
	    format == MTLPixelFormatPVRTC_RGBA_2BPP || format == MTLPixelFormatPVRTC_RGBA_2BPP_sRGB;
	BOOL alpha = format >= MTLPixelFormatPVRTC_RGBA_2BPP;
	NSUInteger w = MAX(_shape.width >> level, 1u), h = MAX(_shape.height >> level, 1u);
	NSUInteger pw = MAX(w, two ? 16u : 8u), ph = MAX(h, 8u);
	unsigned origin[3] = { 0, 0, 0 }, size[3] = { (unsigned)w, (unsigned)h, 1 };
	char why[256] = { 0 };
	uint8_t *pixels;

	if (region.origin.x != 0 || region.origin.y != 0 || region.size.width != w || region.size.height != h ||
	    (w & (w - 1)) != 0 || (h & (h - 1)) != 0 || bytes == NULL) {
		RW_AGAIN("a PVRTC write of %lux%lu at (%lu, %lu) into a %lux%lu level: PVRTC is written whole, with sides "
			 "that are powers of two; not written\n", (unsigned long)region.size.width,
			 (unsigned long)region.size.height, (unsigned long)region.origin.x, (unsigned long)region.origin.y,
			 (unsigned long)w, (unsigned long)h);
		return;
	}
	if ((pixels = hm_malloc(9670, pw * ph * 4)) == NULL) {
		rw_print("no memory to decode a %lux%lu PVRTC level\n", (unsigned long)w, (unsigned long)h);
		return;
	}
	pvr_decode(bytes, two, (int)pw, (int)ph, pixels);
	for (size_t i = 3; !alpha && i < pw * ph * 4; i += 4) {
		pixels[i] = 255;
	}
	if (mesa.texture_write([self mesaTexture], (unsigned)level, (unsigned)slice, origin, size, pixels, pw * 4, why,
			       sizeof(why)) != 0) {
		rw_print("writing decoded PVRTC texels: %s\n", why);
	}
	hm_free(pixels);
}

/* (12-09, metal_nocopy=1) the rows of a region of a mirrored texture copied between the caller's memory it stands for and
 * `bytes` (rows of `stride` bytes, 0: packed); NO for anything else -- not a mirror, inside a command buffer's run, not
 * level 0 of slice 0, a 3D region, or a region outside the texture (the library's road says why) */
- (BOOL)aliothMirrorRows:(void *)bytes stride:(NSUInteger)stride origin:(const unsigned *)origin
		    size:(const unsigned *)size level:(NSUInteger)level slice:(NSUInteger)slice write:(BOOL)write
{
	const NSUInteger t = _mirrorTexel, line = (NSUInteger)size[0] * t, step = stride != 0 ? stride : line;

	if (_mirrorBytes == NULL || alioth_running != 0 || level != 0 || slice != 0 || size[2] > 1 || origin[2] != 0 ||
	    bytes == NULL || (NSUInteger)origin[0] + size[0] > _shape.width ||
	    (NSUInteger)origin[1] + size[1] > MAX(_shape.height, 1u)) {
		return NO;
	}
	for (unsigned y = 0; y < size[1]; y++) {
		char *there = _mirrorBytes + (NSUInteger)(origin[1] + y) * _mirrorRow + (NSUInteger)origin[0] * t;
		char *here = (char *)bytes + (NSUInteger)y * step;

		memcpy(write ? there : here, write ? here : there, line);
	}
	return YES;
}

/* (2026-12-13, S2.4) counted and timed for ca_frames=1's long-frame line; the write itself is the next method */
- (void)replaceRegion:(MTLRegion)region
	  mipmapLevel:(NSUInteger)level
		slice:(NSUInteger)slice
	    withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)stride
	bytesPerImage:(NSUInteger)image
{
	uint64_t began = mach_absolute_time();

	[self aliothReplaceRegion:region mipmapLevel:level slice:slice withBytes:bytes bytesPerRow:stride
		    bytesPerImage:image];
	alioth_frame_count(FC_WRITES, 1);
	alioth_frame_count(FC_WRITE_BYTES, (uint64_t)stride * MAX(region.size.height, (NSUInteger)1) *
	    MAX(region.size.depth, (NSUInteger)1));
	alioth_frame_count(FC_WRITE_T, mach_absolute_time() - began);
}

- (void)aliothReplaceRegion:(MTLRegion)region
		mipmapLevel:(NSUInteger)level
		      slice:(NSUInteger)slice
		  withBytes:(const void *)bytes
		bytesPerRow:(NSUInteger)stride
	      bytesPerImage:(NSUInteger)image
{
	char why[256] = { 0 };
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };

	alioth_census_upload(self, region, level, bytes, stride);      /* (S2.1, metal_stats=1) */
	if (_shape.pixel_format >= MTLPixelFormatPVRTC_RGB_2BPP && _shape.pixel_format <= MTLPixelFormatPVRTC_RGBA_4BPP_sRGB) {
		[self aliothWritePVRTC:bytes level:level slice:slice region:region];
		return;
	}
	/* (12-09, metal_nocopy=1) a mirrored texture written by the processor: into the caller's memory, which is what it
	 * stands for (the GPU's copy is filled from there before the next command buffer that uses it). Inside a command
	 * buffer's run -- a blit done by the processor -- the GPU's copy, as for any texture. */
	if ([self aliothMirrorRows:(void *)bytes stride:stride origin:origin size:size level:level slice:slice write:YES]) {
		return;
	}
	/* (the K40's) planes of a 3D region one at a time when the caller says how far apart they are: the library takes
	 * them packed, rows times height, and bytesPerImage may be more (it was ignored: a padded volume came in sheared) */
	if (size[2] > 1 && image != 0) {
		for (unsigned z = 0; z < size[2]; z++) {
			unsigned at[3] = { origin[0], origin[1], origin[2] + z }, one[3] = { size[0], size[1], 1 };

			if (mesa.texture_write([self mesaTexture], (unsigned)level, (unsigned)slice, at, one,
					       (const char *)bytes + (size_t)z * image, stride, why, sizeof(why)) != 0) {
				rw_print("writing texels: %s\n", why);
				return;
			}
		}
		return;
	}
	if (mesa.texture_write([self mesaTexture], (unsigned)level, (unsigned)slice, origin, size, bytes,
			       stride, why, sizeof(why)) != 0) {
		rw_print("writing texels: %s\n", why);
	}
}

- (void)replaceRegion:(MTLRegion)region
	  mipmapLevel:(NSUInteger)level
	    withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)stride
{
	[self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:stride
	      bytesPerImage:0];
}

- (void)getBytes:(void *)bytes
     bytesPerRow:(NSUInteger)stride
   bytesPerImage:(NSUInteger)image
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
	   slice:(NSUInteger)slice
{
	char why[256] = { 0 };
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };

	/* (12-09, metal_nocopy=1) a mirrored texture read by the processor: from the caller's memory, as written above */
	if ([self aliothMirrorRows:bytes stride:stride origin:origin size:size level:level slice:slice write:NO]) {
		return;
	}
	/* (the K40's) a 3D region plane by plane at the caller's bytesPerImage, as -replaceRegion: above */
	if (size[2] > 1 && image != 0) {
		for (unsigned z = 0; z < size[2]; z++) {
			unsigned at[3] = { origin[0], origin[1], origin[2] + z }, one[3] = { size[0], size[1], 1 };

			if (mesa.texture_read([self mesaTexture], (unsigned)level, (unsigned)slice, at, one,
					      (char *)bytes + (size_t)z * image, stride, why, sizeof(why)) != 0) {
				rw_print("reading texels: %s\n", why);
				return;
			}
		}
		return;
	}
	if (mesa.texture_read([self mesaTexture], (unsigned)level, (unsigned)slice, origin, size, bytes,
			      stride, why, sizeof(why)) != 0) {
		rw_print("reading texels: %s\n", why);
	}
}

- (void)getBytes:(void *)bytes
     bytesPerRow:(NSUInteger)stride
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
{
	[self getBytes:bytes bytesPerRow:stride bytesPerImage:0 fromRegion:region
	   mipmapLevel:level slice:0];
}

- (BOOL)aliothReadDepth:(float *)depth
		 stencil:(uint8_t *)stencil
	      fromRegion:(MTLRegion)region
{
	char why[256] = { 0 };
	unsigned origin[3] = { (unsigned)region.origin.x, (unsigned)region.origin.y,
			       (unsigned)region.origin.z };
	unsigned size[3] = { (unsigned)region.size.width, (unsigned)region.size.height,
			     (unsigned)region.size.depth };

	if (mesa.depth_read == NULL) {
		rw_print("this compiler library has no rwa_depth_read, so it is "
		         "older than this driver and cannot say what a depth buffer holds\n");
		return NO;
	}
	if (mesa.depth_read([self mesaTexture], 0, 0, origin, size, depth, stencil, why,
			    sizeof(why)) != 0) {
		rw_print("reading the depth of a texture: %s\n", why);
		return NO;
	}
	return YES;
}

/* A view of a texture is another texture over the same memory. (The K40, 2026-11-09: nil until
 * the compiler library had rwa_texture_view; SceneKit asks for both forms.) */
- (id)newTextureViewWithPixelFormat:(NSUInteger)format
{
	return [self newTextureViewWithPixelFormat:format textureType:_shape.type
					    levels:NSMakeRange(0, MAX(_shape.mip_levels, 1))
					    slices:NSMakeRange(0, [self aliothSlices])];
}

/* the slices a view of the whole texture spans: Metal counts a cube's faces as slices */
- (NSUInteger)aliothSlices
{
	return MAX(_shape.array_length, 1) * ((_shape.type == 5 || _shape.type == 6) ? 6 : 1);
}

/*
 * THE REST OF WHAT <MTLTexture>, <MTLTextureSPI>, <MTLResource> AND <MTLResourceSPI>
 * REQUIRE: 27 methods with no answer anywhere in this chain before this section. The same
 * three kinds as everywhere else -- served, true by construction, or refused out loud.
 *
 * A view is the texture, or a range of its levels and slices (rwa_texture_subview, 11-09: a
 * pass into one level, a cube's faces sampled as a 2D array), in another format of its texel
 * size or another type Metal allows. With a library older than rwa_texture_subview a range is
 * refused out loud, nil, because a view that aliased the wrong part would be found much later,
 * by a picture that did not change.
 */
/* the shape of a view of `levels` and `slices` of a texture shaped `from`, in shape->type: its
 * own level 0's size -- rwa_texture_subview's, which the library keeps for itself */
static void
alioth_view_shape(struct rwa_texture_shape *shape, const struct rwa_texture_shape *from, NSRange levels,
    NSRange slices)
{
	unsigned l = (unsigned)levels.location;
	BOOL rows = from->type != MTLTextureType1D && from->type != MTLTextureType1DArray;
	BOOL arrayed = shape->type == MTLTextureType1DArray || shape->type == MTLTextureType2DArray ||
	    shape->type == MTLTextureType2DMultisampleArray;

	shape->width = MAX(from->width >> l, 1u);
	shape->height = rows ? MAX(from->height >> l, 1u) : 1;
	shape->depth = from->type == MTLTextureType3D ? MAX(from->depth >> l, 1u) : 1;
	shape->mip_levels = (unsigned)levels.length;
	shape->array_length = shape->type == MTLTextureTypeCubeArray ? (unsigned)slices.length / 6 :
	    arrayed ? (unsigned)slices.length : 1;
}

- (id)newTextureViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
{
	char why[512] = { 0 };
	struct rwa_texture_shape shape = _shape;
	struct rwa_texture *view;
	BOOL whole = levels.location == 0 && levels.length == MAX(_shape.mip_levels, 1) && slices.location == 0 &&
	    slices.length == [self aliothSlices];

	if (mesa.texture_subview == NULL && (mesa.texture_view == NULL || !whole)) {
		RW_AGAIN("a texture view of levels %lu+%lu and slices %lu+%lu, and this compiler library has %s; nil\n",
			 (unsigned long)levels.location, (unsigned long)levels.length, (unsigned long)slices.location,
			 (unsigned long)slices.length, mesa.texture_view == NULL ? "no rwa_texture_view" :
			 "no rwa_texture_subview (views of the whole texture only)");
		return nil;
	}
	shape.pixel_format = (unsigned)format;
	shape.type = (unsigned)type;
	view = mesa.texture_subview != NULL ?
	    mesa.texture_subview([self mesaTexture], &shape, (unsigned)levels.location, (unsigned)levels.length,
		(unsigned)slices.location, (unsigned)slices.length, why, sizeof(why)) :
	    mesa.texture_view([self mesaTexture], &shape, why, sizeof(why));
	if (view == NULL) {
		RW_AGAIN("a texture view of levels %lu+%lu and slices %lu+%lu: %s; nil\n", (unsigned long)levels.location,
			 (unsigned long)levels.length, (unsigned long)slices.location, (unsigned long)slices.length, why);
		return nil;
	}
	alioth_view_shape(&shape, &_shape, levels, slices);
	AliothMetalTexture *texture = [[AliothMetalTexture alloc] initWithAliothDevice:_owner texture:view
										 shape:&shape];

	if (texture != nil) {
		texture->_parent = [self retain];
		texture->_parentLevel = levels.location;
		texture->_parentSlice = slices.location;
		/* (the library's view keeps the texture's swizzle: so does what it is asked) */
		texture->_swizzled = _swizzled;
		texture->_swizzle = _swizzle;
	}
	return texture;
}

/* (the K40's) sampling reads these channels (Metal's MTLTextureSwizzle, each of the texel as its format gives
 * it), by rwa_texture_swizzle; NO, said, when the library cannot. The identity needs nothing. */
- (BOOL)aliothSetSwizzle:(MTLTextureSwizzleChannels)swizzle
{
	const unsigned char channels[4] = { swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha };
	BOOL identity = swizzle.red == MTLTextureSwizzleRed && swizzle.green == MTLTextureSwizzleGreen &&
	    swizzle.blue == MTLTextureSwizzleBlue && swizzle.alpha == MTLTextureSwizzleAlpha;
	char why[256] = { 0 };

	if (identity && !_swizzled) {
		return YES;
	}
	if (mesa.texture_swizzle == NULL) {
		RW_AGAIN("a texture swizzled %u %u %u %u, and this compiler library has no rwa_texture_swizzle; nil\n",
			 channels[0], channels[1], channels[2], channels[3]);
		return NO;
	}
	if (mesa.texture_swizzle([self mesaTexture], channels, why, sizeof(why)) != 0) {
		RW_AGAIN("a texture swizzled %u %u %u %u: %s; nil\n", channels[0], channels[1], channels[2], channels[3],
			 why);
		return NO;
	}
	_swizzled = !identity;
	_swizzle = swizzle;
	return YES;
}

/*
 * (the K40's) What a render pass draws into for an attachment of this texture at `level` and
 * `slice` (a mip level, a cube's face, an array's slice): itself when that is all of a 2D
 * texture, else a 2D view of that one level and slice, made once and kept with the texture --
 * the same object every pass, so its kept surface lets freedreno batch a pass's draws. The pass
 * drew into level 0 and slice 0 whatever it asked for, until 11-09. The view does not retain
 * this texture (it is kept BY it); nil when the library cannot make it.
 */
- (id)aliothAttachmentLevel:(NSUInteger)level slice:(NSUInteger)slice
{
	BOOL ms = _shape.type == MTLTextureType2DMultisample || _shape.type == MTLTextureType2DMultisampleArray;
	NSNumber *key = [NSNumber numberWithUnsignedLongLong:((unsigned long long)level << 32) | slice];
	struct rwa_texture_shape shape = _shape;
	char why[512] = { 0 };
	struct rwa_texture *t;
	AliothMetalTexture *view;

	if (level == 0 && slice == 0 && (_shape.type == MTLTextureType2D || _shape.type == MTLTextureType2DMultisample)) {
		return self;
	}
	@synchronized (self) {
		if ((view = [_attachmentViews objectForKey:key]) != nil) {
			return view;
		}
		if (mesa.texture_subview == NULL) {
			RW_ONCE("a pass into level %lu, slice %lu of a texture, and this compiler library has no "
				"rwa_texture_subview; drawn into the texture as it is\n", (unsigned long)level,
				(unsigned long)slice);
			return nil;
		}
		shape.type = ms ? MTLTextureType2DMultisample : MTLTextureType2D;
		t = mesa.texture_subview([self mesaTexture], &shape, (unsigned)level, 1, (unsigned)slice, 1, why, sizeof(why));
		if (t == NULL) {
			RW_AGAIN("a pass into level %lu, slice %lu of a texture: %s; drawn into the texture as it is\n",
				 (unsigned long)level, (unsigned long)slice, why);
			return nil;
		}
		alioth_view_shape(&shape, &_shape, NSMakeRange(level, 1), NSMakeRange(slice, 1));
		view = [[AliothMetalTexture alloc] initWithAliothDevice:_owner texture:t shape:&shape];
		if (view == nil) {
			return nil;
		}
		if ([self aliothImported]) {
			[view aliothSetImported];
		}
		if (_attachmentViews == nil) {
			_attachmentViews = [[NSMutableDictionary alloc] init];
		}
		[_attachmentViews setObject:view forKey:key];
		[view release];
		return view;
	}
}
- (id)newTextureViewWithPixelFormat:(NSUInteger)format
			textureType:(NSUInteger)type
			     levels:(NSRange)levels
			     slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle
{
	AliothMetalTexture *view = [self newTextureViewWithPixelFormat:format textureType:type levels:levels
							       slices:slices];

	/* (the K40's) the view's own channels, over the texel as its format gives it; until 11-09 ignored */
	if (view != nil && ![view aliothSetSwizzle:swizzle]) {
		[view release];
		return nil;
	}
	return view;
}
- (id)newSharedTextureHandle { return nil; }   /* nothing here is shared between processes */

/* Served out of the shape this texture was made with, which is the only place that
 * knowledge exists: a cube is six faces, everything else is one. (The K40, 2026-11-09:
 * MTLTextureTypeCube is 5 and CubeArray 6 in the iOS 16.5 SDK's MTLTexture.h; this said 3
 * and 4, which are 2DArray and 2DMultisample, and answered six faces for those.) */
- (NSUInteger)numFaces
{
	return (_shape.type == MTLTextureTypeCube || _shape.type == MTLTextureTypeCubeArray) ? 6 : 1;
}
/* The swizzle it was made with (descriptor or view, -aliothSetSwizzle:), else the identity --
 * MTLTextureSwizzleChannelsDefault's quadruple: nothing reorders its channels, red reads red. */
- (MTLTextureSwizzleChannels)swizzle
{
	return _swizzled ? _swizzle : MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
								      MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
}
/* 0, the key of "nothing is swizzled"; else the four channels, a byte each */
- (unsigned int)swizzleKey
{
	return _swizzled ? (unsigned)_swizzle.red | (unsigned)_swizzle.green << 8 | (unsigned)_swizzle.blue << 16 |
	    (unsigned)_swizzle.alpha << 24 : 0;
}
/* Nothing here is a view, so every texture is its own root, and nil is what Apple's own
 * resource answers for one that was allocated rather than derived. */
- (id)rootResource { return nil; }

/*
 * True by construction, and each is a sentence about this driver rather than a shrug:
 *
 *   - nothing aliases: each texture is its own allocation of the compiler library's (a
 *     heap's too: no sub-allocation), and -makeAliasable does nothing, so "does this overlap
 *     that" is NO for every pair, for certain;
 *   - no compression to feed back: freedreno may compress a texture (UBWC; never one a
 *     shader writes since 11-16, air_metal.c texture_of_shape), but that is the GPU's own
 *     business, invisible through every call Metal has;
 *   - nothing is sparse: there is no tail, so its size and its first mipmap are zero;
 *   - nothing is a drawable: a texture of this driver never comes from a CAMetalLayer, it is
 *     the attachment a pass draws into and -getBytes: reads back;
 *   - nothing is purgeable or incomplete, for the reason written over the buffer's pair.
 */
- (BOOL)doesAliasResource:(id)resource { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return NO;
}
- (BOOL)isCompressed             { return NO; }
- (NSInteger)compressionFeedback { return 0; }
- (BOOL)isSparse                 { return NO; }
- (NSUInteger)firstMipmapInTail  { return 0; }
- (NSUInteger)tailSizeInBytes    { return 0; }
- (BOOL)isShareable              { return NO; }
- (BOOL)isDrawable               { return NO; }
- (BOOL)isComplete               { return YES; }
- (void)waitUntilComplete        { }
- (BOOL)isPurgeable              { return NO; }
- (NSUInteger)protectionOptions  { return 0; }
- (NSUInteger)unfilteredResourceOptions { return [self resourceOptions]; }
/* Zero is "not rotated": this texture is not a rotated view of a display surface, which is
 * the only thing in Metal that sets this. */
- (NSUInteger)rotation { return 0; }
/*
 * The identifier an argument buffer would hold for this texture. This driver has no
 * argument buffers -- the device answers no to every tier of them -- and the compiler
 * library hands out no bindless handle, so there is no identifier to give; zero is the one
 * value that cannot be mistaken for a resource, and it is said once because a caller that
 * asks is a caller that was about to write it into a buffer a shader reads.
 */
- (MTLResourceID)gpuResourceID
{
	MTLResourceID resourceID = { 0 };

	RW_ONCE("a GPU resource ID was asked of a texture; this driver has no "
		"argument buffers and no bindless handles, so it answers zero\n");
	return resourceID;
}
- (NSUInteger)gpuHandle { return 0; }
/* Whose allocation this is for the kernel's accounting. We never tell the kernel, so the
 * true answer is this process until somebody says otherwise, and then it is what they said. */
- (int)responsibleProcess
{
	return _responsibleProcess != 0 ? _responsibleProcess : getpid();
}
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }

@end

@implementation AliothMetalSampler

- (instancetype)initWithAliothDevice:(AliothMetalDevice *)device
			      sampler:(struct rwa_sampler *)sampler
			   descriptor:(id)descriptor
{
	/* the initialiser AGXA11FamilySampler sends to super; the descriptor is passed on
	 * because the base keeps it and the pipeline-state assertions taught us not to send
	 * nil to one of these */
	self = [super initWithDevice:device samplerDescriptor:descriptor];
	if (self == nil) {
		mesa.sampler_destroy(sampler);
		return nil;
	}
	_sampler = sampler;
	_descriptor = [descriptor copy];
	return self;
}

- (void)dealloc
{
	if (_sampler != NULL) {
		mesa.sampler_destroy(_sampler);
	}
	[_descriptor release];
	[_clamped release];
	[super dealloc];
}

- (struct rwa_sampler *)mesaSampler { return _sampler; }
- (MTLSamplerDescriptor *)aliothDescriptor { return _descriptor; }

/* (2026-12-10, W11 A2) metal_draw_lean=1: -runDraw:'s read of a sampler's rwa_sampler (set once in -init; no subclass) */
static struct rwa_sampler *
alioth_rwa_sampler(id s)
{
	static Class cls;

	if (cls == Nil) {
		cls = [AliothMetalSampler class];
	}
	return s != nil && object_getClass(s) == cls ? ((AliothMetalSampler *)s)->_sampler : [s mesaSampler];
}

/*
 * (the K40's) -set...SamplerState:lodMinClamp:lodMaxClamp:atIndex: replaces the sampler's own lod range for that one
 * binding. The compiler library takes the range when a sampler is made, so a binding with a range of its own gets a
 * sampler made for it: the same descriptor with the binding's range, made once per range and kept here. Until
 * 11-16 the range was said and dropped -- and in the compute encoder the saying also dropped every later dispatch of
 * the encoder (its one "refused" flag). At most 16 ranges are kept; past that the old ones are let go (a work that
 * uses one retains it).
 */
- (id)aliothWithLodMin:(float)lodMin max:(float)lodMax
{
	if (_descriptor == nil ||
	    ([_descriptor lodMinClamp] == lodMin && [_descriptor lodMaxClamp] == lodMax)) {
		return self;
	}
	NSString *key = [NSString stringWithFormat:@"%a %a", (double)lodMin, (double)lodMax];

	@synchronized (self) {
		id made = [_clamped objectForKey:key];

		if (made != nil) {
			return made;
		}
		MTLSamplerDescriptor *ranged = [[_descriptor copy] autorelease];

		[ranged setLodMinClamp:lodMin];
		[ranged setLodMaxClamp:lodMax];
		made = [[self device] newSamplerStateWithDescriptor:ranged];
		if (made == nil) {
			return self;    /* (the device said why) */
		}
		if (_clamped == nil) {
			_clamped = [[NSMutableDictionary alloc] init];
		} else if ([_clamped count] >= 16) {
			[_clamped removeAllObjects];
		}
		[_clamped setObject:made forKey:key];
		[made release];
		return made;
	}
}

@end

@implementation AliothMetalDepthStencilState

- (instancetype)initWithAliothDevice:(AliothMetalDevice *)device
				state:(struct rwa_depth_stencil *)state
			   descriptor:(MTLDepthStencilDescriptor *)descriptor
{
	/* The base class's own designated initialiser, which validates the descriptor,
	 * sends `init` to super and fills _device and _label (0x181a29b38). The descriptor
	 * is handed on for the same reason the sampler's is: the base reads it, and a nil
	 * there is reported by Apple's own validation. */
	self = [super initWithDevice:device depthStencilDescriptor:descriptor];
	if (self == nil) {
		mesa.depth_stencil_destroy(state);
		return nil;
	}
	_state = state;

	/*
	 * The four answers <MTLDepthStencilStateSPI> requires and the base class gives as
	 * NO (nil-stubs at 0x181b1b5e0 and its neighbours). They are the only methods of
	 * this object that are a statement about what it will do, so they are derived from
	 * the descriptor rather than left at a default that would be false for every state
	 * that writes anything.
	 *
	 * "Reads" means the test consults the buffer: MTLCompareFunctionAlways consults
	 * nothing, anything else does. For the stencil an operation other than Keep also
	 * reads it, because incrementing or inverting a value means fetching it first.
	 */
	MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil],
					   [descriptor backFaceStencil] };

	_writesDepth = [descriptor isDepthWriteEnabled];
	_readsDepth = [descriptor depthCompareFunction] != MTLCompareFunctionAlways;
	for (unsigned i = 0; i < 2; i++) {
		MTLStencilDescriptor *f = faces[i];
		BOOL keeps;

		if (f == nil) {
			continue;   /* null_resettable, so this is Metal's default: no stencil */
		}
		keeps = [f stencilFailureOperation] == MTLStencilOperationKeep &&
			[f depthFailureOperation] == MTLStencilOperationKeep &&
			[f depthStencilPassOperation] == MTLStencilOperationKeep;
		if ([f stencilCompareFunction] != MTLCompareFunctionAlways || !keeps) {
			_readsStencil = YES;
		}
		if (!keeps && [f writeMask] != 0) {
			_writesStencil = YES;
		}
	}
	/* (2026-12-22, #11) in short, for metal_stats=1's census: MTLCompareFunction and MTLStencilOperation numbers
	 * (compare 0 never .. 7 always; operation 0 keep, 1 zero, 2 replace, 3 increment-clamp, 4 decrement-clamp,
	 * 5 invert, 6 increment-wrap, 7 decrement-wrap) */
	size_t at = (size_t)snprintf(_summary, sizeof(_summary), "depth %lu%s",
	    (unsigned long)[descriptor depthCompareFunction], _writesDepth ? " w" : "");
	for (unsigned i = 0; i < 2 && at < sizeof(_summary); i++) {
		MTLStencilDescriptor *f = faces[i];

		if (f != nil) {
			at += (size_t)snprintf(_summary + at, sizeof(_summary) - at,
			    ", %s stencil %lu %lu/%lu/%lu r%02lx w%02lx", i == 0 ? "front" : "back",
			    (unsigned long)[f stencilCompareFunction], (unsigned long)[f stencilFailureOperation],
			    (unsigned long)[f depthFailureOperation], (unsigned long)[f depthStencilPassOperation],
			    (unsigned long)[f readMask], (unsigned long)[f writeMask]);
		}
	}
	return self;
}

- (const char *)aliothSummary { return _summary; }

- (void)dealloc
{
	if (_state != NULL) {
		mesa.depth_stencil_destroy(_state);
	}
	[super dealloc];
}

- (struct rwa_depth_stencil *)mesaDepthStencil { return _state; }

/* (2026-12-10, W11 A2) metal_draw_lean=1: -runDraw:'s read of a depth/stencil state's (set once in -init; no subclass) */
static struct rwa_depth_stencil *
alioth_rwa_depth_stencil(id d)
{
	static Class cls;

	if (cls == Nil) {
		cls = [AliothMetalDepthStencilState class];
	}
	return d != nil && object_getClass(d) == cls ? ((AliothMetalDepthStencilState *)d)->_state : [d mesaDepthStencil];
}

- (BOOL)readsDepth    { return _readsDepth; }
- (BOOL)writesDepth   { return _writesDepth; }
- (BOOL)readsStencil  { return _readsStencil; }
- (BOOL)writesStencil { return _writesStencil; }

@end

/*
 * (the K40's) Metal's pipeline reflection, made of what the compiler library read out of Apple's metadata
 * (rwa_render_arguments, rwa_compute_arguments): MTLArgument and the iOS 16 MTLBinding in one object, MTLStructType,
 * MTLStructMember, MTLArrayType, and MTLRenderPipelineReflection / MTLComputePipelineReflection. Metal's own classes
 * are made by its compiler, which is nil here, so it was reflection that was nil -- and SpriteKit's renderer (Jet)
 * and SceneKit look every argument up BY NAME in -vertexArguments / -fragmentArguments and bind at the index it
 * reports (SceneKit also finds a buffer's members by name). With nil they bound nothing: "FastSingle_FragFunc reads
 * texture 0 and 0 textures were bound". These answer by the protocols' selectors; nothing checks their class.
 */

/* MTLDataType from a type name as Apple's metadata writes it ("float4x4", "half3", "packed_float3", "uint") */
static NSUInteger
alioth_data_type(const char *type)
{
	static const struct {
		const char *name;
		NSUInteger scalar;
	} bases[] = {
		{ "float", MTLDataTypeFloat }, { "half", MTLDataTypeHalf }, { "int", MTLDataTypeInt },
		{ "uint", MTLDataTypeUInt }, { "short", MTLDataTypeShort }, { "ushort", MTLDataTypeUShort },
		{ "char", MTLDataTypeChar }, { "uchar", MTLDataTypeUChar }, { "bool", MTLDataTypeBool },
	};

	if (type == NULL) {
		return MTLDataTypeNone;
	}
	if (strncmp(type, "packed_", 7) == 0) {
		type += 7;
	}
	for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
		size_t n = strlen(bases[i].name);
		const char *rest = type + n;

		if (strncmp(type, bases[i].name, n) != 0) {
			continue;
		}
		if (*rest == '\0') {
			return bases[i].scalar;
		}
		if (rest[0] >= '2' && rest[0] <= '4') {
			unsigned columns = (unsigned)(rest[0] - '0');

			if (rest[1] == '\0') {
				return bases[i].scalar + (columns - 1);         /* Float2 = Float + 1, ... */
			}
			if (rest[1] == 'x' && rest[2] >= '2' && rest[2] <= '4' && rest[3] == '\0') {
				unsigned rows = (unsigned)(rest[2] - '0');

				if (bases[i].scalar == MTLDataTypeFloat) {
					return MTLDataTypeFloat2x2 + (columns - 2) * 3 + (rows - 2);
				}
				if (bases[i].scalar == MTLDataTypeHalf) {
					return MTLDataTypeHalf2x2 + (columns - 2) * 3 + (rows - 2);
				}
			}
		}
	}
	return MTLDataTypeNone;
}

@interface AliothMetalArrayType : NSObject {
@public
	NSUInteger elementType, arrayLength, stride;
}
@end

@implementation AliothMetalArrayType
- (NSUInteger)dataType                  { return MTLDataTypeArray; }
- (NSUInteger)elementType               { return elementType; }
- (NSUInteger)arrayLength               { return arrayLength; }
- (NSUInteger)stride                    { return stride; }
- (NSUInteger)argumentIndexStride       { return 0; }
- (id)elementStructType                 { return nil; }
- (id)elementArrayType                  { return nil; }
- (id)elementTextureReferenceType       { return nil; }
- (id)elementPointerType                { return nil; }
@end

@interface AliothMetalStructType : NSObject {
@public
	NSArray *members;                       /* AliothMetalStructMember each */
}
@end

@interface AliothMetalStructMember : NSObject {
@public
	NSString *name;
	NSUInteger offset, dataType;
	AliothMetalStructType *structType;      /* a struct member: empty, its members are not kept */
	AliothMetalArrayType *arrayType;        /* "T[n]" */
}
@end

@implementation AliothMetalStructMember
- (NSString *)name                      { return name; }
- (NSUInteger)offset                    { return offset; }
- (NSUInteger)dataType                  { return dataType; }
- (id)structType                        { return structType; }
- (id)arrayType                         { return arrayType; }
- (id)textureReferenceType              { return nil; }
- (id)pointerType                       { return nil; }
- (NSUInteger)argumentIndex             { return 0; }

- (void)dealloc
{
	[name release];
	[structType release];
	[arrayType release];
	[super dealloc];
}
@end

@implementation AliothMetalStructType
- (NSUInteger)dataType                  { return MTLDataTypeStruct; }
- (NSArray *)members                    { return members; }

- (id)memberByName:(NSString *)name
{
	for (AliothMetalStructMember *m in members) {
		if ([m->name isEqualToString:name]) {
			return m;
		}
	}
	return nil;
}

- (void)dealloc
{
	[members release];
	[super dealloc];
}
@end

/* a buffer's struct, from air.struct_type_info's members */
static AliothMetalStructType *
alioth_struct_type(const struct rwa_struct_member *members, unsigned count)
{
	AliothMetalStructType *type = [[AliothMetalStructType alloc] init];
	NSMutableArray *list = [[NSMutableArray alloc] initWithCapacity:count];

	for (unsigned i = 0; i < count; i++) {
		AliothMetalStructMember *m = [[AliothMetalStructMember alloc] init];
		const char *tn = members[i].type_name ? members[i].type_name : "";
		const char *bracket = strchr(tn, '[');

		m->name = [[NSString alloc] initWithUTF8String:members[i].name ? members[i].name : ""];
		m->offset = members[i].offset;
		if (members[i].is_struct) {
			m->dataType = MTLDataTypeStruct;
			m->structType = [[AliothMetalStructType alloc] init];
		} else if (bracket != NULL) {
			char element[64];
			size_t n = MIN((size_t)(bracket - tn), sizeof(element) - 1);
			unsigned long length = strtoul(bracket + 1, NULL, 10);

			memcpy(element, tn, n);
			element[n] = '\0';
			m->dataType = MTLDataTypeArray;
			m->arrayType = [[AliothMetalArrayType alloc] init];
			m->arrayType->elementType = alioth_data_type(element);
			m->arrayType->arrayLength = length;
			m->arrayType->stride = length != 0 ? members[i].size / length : 0;
		} else {
			m->dataType = alioth_data_type(tn);
		}
		[list addObject:m];
		[m release];
	}
	type->members = list;
	return [type autorelease];
}

@interface AliothMetalArgument : NSObject {
@public
	NSString *name;
	NSUInteger type, access, index, size, align, dataType, textureType, textureDataType, arrayLength;
	BOOL active, depth;
	AliothMetalStructType *structType;
}
@end

@implementation AliothMetalArgument
/* MTLArgument */
- (NSString *)name                      { return name; }
- (NSUInteger)type                      { return type; }     /* MTLArgumentType and MTLBindingType agree */
- (NSUInteger)access                    { return access; }
- (NSUInteger)index                     { return index; }
- (BOOL)isActive                        { return active; }
- (NSUInteger)bufferAlignment           { return align; }
- (NSUInteger)bufferDataSize            { return size; }
- (NSUInteger)bufferDataType            { return dataType; }
- (id)bufferStructType                  { return structType; }
- (id)bufferPointerType                 { return nil; }
- (NSUInteger)threadgroupMemoryAlignment { return align; }
- (NSUInteger)threadgroupMemoryDataSize { return size; }
- (NSUInteger)textureType               { return textureType; }
- (NSUInteger)textureDataType           { return textureDataType; }
- (BOOL)isDepthTexture                  { return depth; }
- (NSUInteger)arrayLength               { return arrayLength; }
/* MTLBinding and its kin, iOS 16 */
- (BOOL)isUsed                          { return active; }
- (BOOL)isArgument                      { return NO; }
- (NSUInteger)objectPayloadAlignment    { return 0; }
- (NSUInteger)objectPayloadDataSize     { return 0; }

- (NSString *)description
{
	return [NSString stringWithFormat:@"<AliothMetalArgument %@: type %lu index %lu%s>", name, (unsigned long)type,
	    (unsigned long)index, active ? "" : ", inactive"];
}

- (void)dealloc
{
	[name release];
	[structType release];
	[super dealloc];
}
@end

static NSArray *
alioth_arguments(const struct rwa_argument *args, unsigned count)
{
	NSMutableArray *list = [NSMutableArray arrayWithCapacity:count];

	for (unsigned i = 0; i < count; i++) {
		const struct rwa_argument *a = &args[i];
		AliothMetalArgument *m = [[AliothMetalArgument alloc] init];
		BOOL half = a->element_bits == 16;

		m->name = [[NSString alloc] initWithUTF8String:a->name ? a->name : ""];
		m->type = a->kind;
		m->access = a->access;
		m->index = a->index;
		m->active = a->active != 0;
		m->size = a->size;
		m->align = a->align;
		m->arrayLength = a->array_length != 0 ? a->array_length : 1;
		m->textureType = a->type_known ? a->texture_type : MTLTextureType2D;
		m->textureDataType = a->element == 1 ? (half ? MTLDataTypeHalf : MTLDataTypeFloat) :
		    a->element == 2 ? (half ? MTLDataTypeShort : MTLDataTypeInt) :
		    a->element == 3 ? (half ? MTLDataTypeUShort : MTLDataTypeUInt) : MTLDataTypeNone;
		m->depth = a->is_depth != 0;
		if (a->kind == MTLArgumentTypeBuffer) {
			m->dataType = alioth_data_type(a->type_name);
			/* a struct: its members when the metadata lists them, an empty struct when it does not */
			if (a->member_count != 0 || (m->dataType == MTLDataTypeNone && a->type_name && a->type_name[0])) {
				m->dataType = MTLDataTypeStruct;
				m->structType = [alioth_struct_type(a->members, a->member_count) retain];
			}
		}
		[list addObject:m];
		[m release];
	}
	return list;
}

@interface AliothMetalReflection : NSObject {
@public
	NSArray *vertex, *fragment;             /* a compute pipeline's arguments are `vertex` */
}
@end

@implementation AliothMetalReflection
- (NSArray *)vertexArguments            { return vertex; }
- (NSArray *)fragmentArguments          { return fragment; }
- (NSArray *)tileArguments              { return @[]; }
- (NSArray *)vertexBindings             { return vertex; }
- (NSArray *)fragmentBindings           { return fragment; }
- (NSArray *)tileBindings               { return @[]; }
- (NSArray *)objectBindings             { return @[]; }
- (NSArray *)meshBindings               { return @[]; }
- (NSArray *)arguments                  { return vertex; }
- (NSArray *)bindings                   { return vertex; }

- (void)dealloc
{
	[vertex release];
	[fragment release];
	[super dealloc];
}
@end

/* The first few reflections of a process written down: what a framework is told it may bind, by name */
static void
alioth_reflection_note(const char *what, const struct rwa_argument *args, unsigned count)
{
	static _Atomic unsigned told;
	char line[640];
	size_t k;

	if (told >= 12) {
		return;
	}
	told++;
	k = (size_t)snprintf(line, sizeof(line), "reflection of %s:", what);
	for (unsigned i = 0; i < count && k < sizeof(line) - 1; i++) {
		static const char *const kinds[] = { "buffer", "threadgroup", "texture", "sampler" };

		k += (size_t)snprintf(line + k, sizeof(line) - k, " %s=%s %u%s", args[i].name ? args[i].name : "?",
		    args[i].kind < 4 ? kinds[args[i].kind] : "?", args[i].index, args[i].active ? "" : " (unused)");
	}
	rw_print("%s\n", line);
}

/*
 * (12-09, W9 A3.2: metal_nocopy=1) The [[buffer(n)]] (written[0]) and [[texture(n)]] (written[1]) slots a function stores
 * to, one bit each, from its reflection: rwa_argument.access 1 (read-write) or 2 (write) -- the module's own air.read_write
 * / air.write, which a `device` pointer that is not const and a texture with access::write carry. What a command
 * buffer's mirrors are copied back after (AliothMirror): a buffer bound only where a function reads (`constant`, `const
 * device`) is not, so the processor may go on writing it.
 */
static void
alioth_written_slots(const struct rwa_argument *args, unsigned count, uint64_t written[2])
{
	for (unsigned i = 0; i < count; i++) {
		unsigned kind = args[i].kind == 0 ? 0 : args[i].kind == 2 ? 1 : 2;     /* RWA_ARGUMENT_BUFFER, _TEXTURE */

		if (args[i].access == 0 || kind == 2) {
			continue;
		}
		for (unsigned k = 0; k < MAX(args[i].array_length, 1u) && args[i].index + k < 64; k++) {
			written[kind] |= 1ull << (args[i].index + k);
		}
	}
}

@implementation AliothMetalComputePipeline

/* (12-09, metal_nocopy=1) the slots the kernel stores to (alioth_written_slots); every slot when it cannot be told */
- (uint64_t)aliothWrittenSlots:(unsigned)stage textures:(BOOL)textures
{
	(void)stage;
	if (!__atomic_load_n(&_writtenKnown, __ATOMIC_ACQUIRE)) {
		enum { MAX_ARGS = 128 };
		struct rwa_argument *args = hm_calloc(10645, MAX_ARGS, sizeof(*args));
		uint64_t written[2] = { 0, 0 };
		unsigned count = 0;
		char why[256] = { 0 };

		if (args == NULL || mesa.compute_arguments == NULL ||
		    mesa.compute_arguments(_compute, args, MAX_ARGS, &count, why, sizeof(why)) != 0) {
			written[0] = written[1] = ~0ull;
		} else {
			alioth_written_slots(args, count, written);
		}
		hm_free(args);
		_written[0] = written[0];
		_written[1] = written[1];
		__atomic_store_n(&_writtenKnown, 1, __ATOMIC_RELEASE);
	}
	return _written[textures ? 1 : 0];
}

- (instancetype)initWithAliothDevice:(AliothMetalDevice *)device
			     compute:(struct rwa_compute *)compute
				info:(const struct rwa_compute_info *)info
			  descriptor:(id)descriptor
{
	/* _MTLComputePipelineState's designated initialiser is the one AGX sends to super
	 * (0x2092477e0 -> 0x181a2e068). The descriptor must not be nil: the base asserts on
	 * that at its own line 1504, and the first version of this passed nil and was killed
	 * by it. */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		mesa.compute_destroy(compute);
		return nil;
	}
	_owner = device;
	_compute = compute;
	_info = *info;
	/* and the same for a kernel with a set, for the same reason */
	if (_info.argbuf_mask != 0) {
		RW_ONCE("a compute pipeline declares argument buffers at Metal buffer indices "
			"%#x; their members are bound from what an MTLArgumentEncoder "
			"recorded\n", _info.argbuf_mask);
	}
	return self;
}

- (void)dealloc
{
	if (_compute != NULL) {
		mesa.compute_destroy(_compute);
	}
	hm_free(_trace);           /* (2026-12-23, metal_draw_trace=N; NULL without it) */
	[super dealloc];
}

- (struct rwa_compute *)compute
{
	return _compute;
}

- (void)aliothTraceKeep:(struct alioth_trace_pipe *)trace
{
	hm_free(_trace);
	_trace = trace;
}

- (const struct alioth_trace_pipe *)aliothTrace { return _trace; }

- (id)aliothReflection
{
	enum { MAX_ARGS = 128 };
	struct rwa_argument *args;
	unsigned count = 0;
	char why[512] = { 0 };

	if (mesa.compute_arguments == NULL) {
		RW_ONCE("pipeline reflection was asked for and this compiler library has no rwa_compute_arguments: nil\n");
		return nil;
	}
	if ((args = hm_calloc(10723, MAX_ARGS, sizeof(*args))) == NULL) {
		return nil;
	}
	if (mesa.compute_arguments(_compute, args, MAX_ARGS, &count, why, sizeof(why)) != 0) {
		rw_print("pipeline reflection: %s\n", why);
		hm_free(args);
		return nil;
	}
	alioth_reflection_note("a kernel", args, count);
	AliothMetalReflection *reflection = [[AliothMetalReflection alloc] init];

	reflection->vertex = [alioth_arguments(args, count) retain];
	reflection->fragment = [[NSArray alloc] init];
	hm_free(args);
	return [reflection autorelease];
}

/* The three the base class answers with nothing at all (docs/metal.md 10.8), so they can
 * only come from whoever compiled the shader -- which is why the contract carries them. */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _info.max_threads_per_group; }
- (NSUInteger)threadExecutionWidth          { return _info.thread_execution_width; }
- (NSUInteger)staticThreadgroupMemoryLength { return _info.static_shared_bytes; }

- (id)device { return _owner; }

@end

@implementation AliothMetalRenderPipeline

- (instancetype)initWithAliothDevice:(AliothMetalDevice *)device
			       render:(struct rwa_render *)render
				 info:(const struct rwa_render_info *)info
			   descriptor:(id)descriptor
{
	/* the initialiser AGXA11FamilyRenderPipeline sends to super (0x181a294dc), and a real
	 * descriptor, for the reason the compute one learned at its own line 1504 */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		mesa.render_destroy(render);
		return nil;
	}
	_owner = device;
	_render = render;
	_info = *info;
	if (info->generated_vertex_stage) {
		rw_print("this pipeline's vertex stage was generated, so what it "
		         "draws is the fragment shader over the whole attachment\n");
	}
	/* The first pipeline of this process whose shaders declare an ARGUMENT BUFFER, named
	 * once: every measurement this port has of argument buffers is on the host, and this
	 * line is how a boot says a pipeline with a set was built at all. The indices matter
	 * because the draw binds nothing of that set out of the buffer table -- it binds what
	 * the encoder recorded for whatever buffer is bound there. */
	if (info->vertex_argbuf_mask != 0 || info->fragment_argbuf_mask != 0) {
		RW_ONCE("a render pipeline declares argument buffers: the vertex stage at "
			"Metal buffer indices %#x and the fragment stage at %#x. Their members "
			"are bound from what an MTLArgumentEncoder recorded, and a buffer "
			"bound there that nobody encoded is refused by name\n",
			info->vertex_argbuf_mask, info->fragment_argbuf_mask);
	}
	return self;
}

- (void)dealloc
{
	if (_render != NULL) {
		mesa.render_destroy(_render);
	}
	hm_free(_trace);           /* (2026-12-23, metal_draw_trace=N; NULL without it) */
	[super dealloc];
}

- (struct rwa_render *)render { return _render; }

- (void)aliothTraceKeep:(struct alioth_trace_pipe *)trace
{
	hm_free(_trace);
	_trace = trace;
}

- (const struct alioth_trace_pipe *)aliothTrace { return _trace; }

/* (12-09, metal_nocopy=1) the slots a stage stores to (alioth_written_slots); every slot when it cannot be told */
- (uint64_t)aliothWrittenSlots:(unsigned)stage textures:(BOOL)textures
{
	if (!__atomic_load_n(&_writtenKnown, __ATOMIC_ACQUIRE)) {
		enum { MAX_ARGS = 128 };
		struct rwa_argument *args = hm_calloc(10810, MAX_ARGS, sizeof(*args));
		uint64_t written[2][2] = { { 0, 0 }, { 0, 0 } };
		char why[256] = { 0 };

		for (unsigned s = 0; s < 2; s++) {
			unsigned count = 0;

			if (args == NULL || mesa.render_arguments == NULL ||
			    mesa.render_arguments(_render, s, args, MAX_ARGS, &count, why, sizeof(why)) != 0) {
				written[s][0] = written[s][1] = ~0ull;
			} else {
				alioth_written_slots(args, count, written[s]);
			}
		}
		hm_free(args);
		memcpy(_written, written, sizeof(_written));
		__atomic_store_n(&_writtenKnown, 1, __ATOMIC_RELEASE);
	}
	return _written[stage != 0][textures ? 1 : 0];
}

- (id)aliothReflection
{
	enum { MAX_ARGS = 128 };
	struct rwa_argument *args[2];
	unsigned count[2] = { 0, 0 };
	char why[512] = { 0 };
	AliothMetalReflection *reflection = nil;

	if (mesa.render_arguments == NULL) {
		RW_ONCE("pipeline reflection was asked for and this compiler library has no rwa_render_arguments: nil\n");
		return nil;
	}
	args[0] = hm_calloc(10843, MAX_ARGS, sizeof(struct rwa_argument));
	args[1] = hm_calloc(10844, MAX_ARGS, sizeof(struct rwa_argument));
	if (args[0] == NULL || args[1] == NULL) {
		goto out;
	}
	for (unsigned stage = 0; stage < 2; stage++) {
		if (mesa.render_arguments(_render, stage, args[stage], MAX_ARGS, &count[stage], why, sizeof(why)) != 0) {
			rw_print("pipeline reflection: %s\n", why);
			goto out;
		}
	}
	alioth_reflection_note("a vertex function", args[0], count[0]);
	alioth_reflection_note("a fragment function", args[1], count[1]);
	reflection = [[[AliothMetalReflection alloc] init] autorelease];
	reflection->vertex = [alioth_arguments(args[0], count[0]) retain];
	reflection->fragment = [alioth_arguments(args[1], count[1]) retain];
out:
	hm_free(args[0]);
	hm_free(args[1]);
	return reflection;
}

- (BOOL)writesDepth           { return _info.fragment_writes_depth != 0; }
- (unsigned)vertexStreamMask  { return _info.vertex_stream_mask; }
- (unsigned)vertexStreamCount { return _info.vertex_streams; }

/* (2026-12-10, W11 A2) metal_draw_lean=1: -runDraw:'s three reads of its pipeline (-render, -vertexStreamMask,
 * -vertexStreamCount) in one, the ivars themselves (set in -init; no subclass); nil reads as the messages would */
static struct rwa_render *
alioth_render_parts(AliothMetalRenderPipeline *p, unsigned *mask, unsigned *count)
{
	*mask = p != nil ? p->_info.vertex_stream_mask : 0;
	*count = p != nil ? p->_info.vertex_streams : 0;
	return p != nil ? p->_render : NULL;
}
- (unsigned)vertexElementCount { return _info.vertex_attribute_count; }
- (unsigned)vertexElementAttribute:(unsigned)index
{
	unsigned n = sizeof(_info.vertex_attribute_index) /
		     sizeof(_info.vertex_attribute_index[0]);

	/* ~0u and not 0 for an index past the end: attribute 0 is a real answer, and a
	 * caller that asked for element 5 of a pipeline with two would otherwise read the
	 * mapping as if it had five. */
	return index < _info.vertex_attribute_count && index < n
	    ? _info.vertex_attribute_index[index] : ~0u;
}
- (id)device                  { return _owner; }

/* The base class answers this one with `mov x0, #0; ret` (0x181b0eee0), and a zero would read
 * as "no threads"; the number is the one the compiler library reports for a compiled stage. */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (BOOL)threadgroupSizeMatchesTileSize      { return NO; }
- (NSUInteger)imageblockSampleLength        { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dimensions
{
	(void)dimensions;
	return 0;
}

/* The last two of <MTLRenderPipelineStateSPI> that nothing in this chain answered. Shader
 * debug information is what Metal's own debugger reads out of a pipeline built with it;
 * there is none here, and nil is the answer Apple's driver gives for a pipeline that was
 * built without it, so the caller already has this path. */
- (id)newVertexShaderDebugInfo   { return nil; }
- (id)newFragmentShaderDebugInfo { return nil; }

@end

/*
 * (the K40's, 11-16) RECYCLED WORKS. One AliothMetalWork is made per draw (~2.4 KB: its binding tables are fixed
 * arrays of 32) and freed with its command buffer, and Flutter's raster thread spent ~12% of its running time in
 * malloc and free for them (round b10's psample of Runner: objc_alloc_init under -recordDraw: 7.3%,
 * small_free_list_add_ptr 5.9%; ~29000 draws a second). A work let go now goes back to a pool -- what the runtime
 * keeps for the object let go first (objc_destructInstance: side-table counts, weak references, associations) -- and
 * the next +allocWithZone: takes it back zeroed (objc_constructInstance), at most 512 kept, an exact AliothMetalWork
 * only. Boot-arg metal_work_pool=0: malloc and free every time, as before.
 */
static os_unfair_lock alioth_work_lock = OS_UNFAIR_LOCK_INIT;
/* (11-17: 2048, was 512 -- the run thread keeps ~9 of Flutter's 48-draw buffers in flight and their works alive until
 * each completes; 2048 x ~2.4 KB is at most ~5 MB kept, and only after such a peak) */
static void *alioth_work_pool[2048];
static unsigned alioth_work_pooled;

static BOOL
alioth_work_pool_on(void)
{
	static dispatch_once_t once;
	static BOOL on = YES;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		on = !(sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "metal_work_pool=0") != NULL);
	});
	return on;
}

/*
 * (2026-12-09, W10 P2a) Boot-arg metal_work_lazy=1: A WORK CLEARED AT RECYCLE, UP TO WHAT IT USED. +allocWithZone:
 * zeroed the whole of a pooled work (~2.4 KB) at every draw -- memset under it was 1.6-2.4 % of Flutter's Runner (W10's
 * profiles) -- when most of it is eight binding tables of 32 entries (vertex buffers and their offsets, buffers and
 * their offsets, textures, samplers, the vertex stage's textures and samplers) of which a draw fills a few. Now -dealloc
 * clears a work going back to the pool, each table only up to its count and everything else whole, and +allocWithZone:
 * takes it back as it is.
 *
 * Why the rest is zero already: every writer of a table writes the indices below the count it sets in the same place
 * (-recordDraw:..., -aliothDispatchWork:; the clear-only and discard works set no table), and nothing writes one past
 * it -- every reader stops at the count (the run, -aliothRetainReferences, -aliothKeepReferencesIn:, -dealloc, the
 * mirrors' and shadows' walks). So an entry at or past a count is still the zero the last clear (or the runtime's
 * calloc, for a fresh work) left, and the work comes back byte for byte as the memset made it. The tables' places are
 * read once from the runtime (ivar_getOffset), checked to be eight separate 32-entry arrays in order; anything else
 * and the switch says so and stays off.
 *
 * metal_work_lazy=2, the checker: the same, and +allocWithZone: compares every byte of the work it takes back with
 * zero, says the first that is not (its offset and the ivar holding it), and zeroes the whole as before. Off (the
 * default): the whole memset at +allocWithZone:, as before.
 */
static struct alioth_work_table {
	ptrdiff_t at;           /* where the table starts in the instance */
	unsigned count;         /* which count bounds it (alioth_work_used) */
} alioth_work_tables[8];
_Static_assert(sizeof(size_t) == sizeof(void *) && sizeof(id) == sizeof(void *),
    "metal_work_lazy takes every entry of a work's tables (ids and size_t offsets) as one word");
static size_t alioth_work_size;

static int
alioth_work_lazy(void)
{
	static dispatch_once_t once;
	static int lazy;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;
		const char *at;
		Class cls = objc_getClass("AliothMetalWork");
		static const char *names[8] = { "vertexBuffers", "vertexBufferOffsets", "buffers", "bufferOffsets",
			"textures", "samplers", "vertexTextures", "vertexSamplers" };
		static const unsigned counts[8] = { 0, 0, 1, 1, 2, 3, 4, 5 };

		if (!alioth_work_pool_on() || sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0 ||
		    (at = strstr(args, "metal_work_lazy=")) == NULL || (at != args && at[-1] != ' ')) {
			return;
		}
		int asked = atoi(at + strlen("metal_work_lazy="));

		if (asked != 1 && asked != 2) {
			return;
		}
		alioth_work_size = cls != Nil ? class_getInstanceSize(cls) : 0;
		for (unsigned i = 0; i < 8; i++) {
			Ivar v = cls != Nil ? class_getInstanceVariable(cls, names[i]) : NULL;

			alioth_work_tables[i].at = v != NULL ? ivar_getOffset(v) : -1;
			alioth_work_tables[i].count = counts[i];
		}
		/* (eight arrays of RW_MAX_BUFFERS words in this order, apart, inside the instance) */
		ptrdiff_t end = 0;

		for (unsigned i = 0; i < 8; i++) {
			if (alioth_work_tables[i].at < end) {
				rw_print("metal_work_lazy=%d: AliothMetalWork's table %s is not where this expects it; works are "
				    "zeroed whole, as without it\n", asked, names[i]);
				return;
			}
			end = alioth_work_tables[i].at + (ptrdiff_t)(RW_MAX_BUFFERS * sizeof(void *));
		}
		if ((size_t)end > alioth_work_size) {
			rw_print("metal_work_lazy=%d: AliothMetalWork is smaller than its tables; works are zeroed whole\n", asked);
			return;
		}
		lazy = asked;
		rw_print("metal_work_lazy=%d: a pooled work is cleared at recycle up to its counts (%zu bytes a work in "
		    "all)%s\n", lazy, alioth_work_size, lazy == 2 ? "; checked against a zeroed one when taken back" : "");
	});
	return lazy;
}

/* (W10 P2a) entry `count` of a work's counts, as alioth_work_tables names them */
static unsigned
alioth_work_used(AliothMetalWork *w, unsigned count)
{
	unsigned n = count == 0 ? w->vertexBufferCount : count == 1 ? w->count : count == 2 ? w->textureCount :
	    count == 3 ? w->samplerCount : count == 4 ? w->vertexTextureCount : w->vertexSamplerCount;

	return MIN(n, (unsigned)RW_MAX_BUFFERS);
}

/* (W10 P2a) metal_work_lazy: a work's bytes zeroed (objc_destructInstance done), its tables only up to their counts --
 * the counts read before any of it is cleared. The bytes zeroed. */
static size_t
alioth_work_clear_used(AliothMetalWork *w)
{
	char *base = (char *)w;
	unsigned used[8];
	size_t at = 0, zeroed = 0;

	for (unsigned i = 0; i < 8; i++) {
		used[i] = alioth_work_used(w, alioth_work_tables[i].count);
	}
	for (unsigned i = 0; i < 8; i++) {
		size_t to = (size_t)alioth_work_tables[i].at + used[i] * sizeof(void *);

		memset(base + at, 0, to - at);
		zeroed += to - at;
		at = (size_t)alioth_work_tables[i].at + RW_MAX_BUFFERS * sizeof(void *);
	}
	memset(base + at, 0, alioth_work_size - at);
	return zeroed + (alioth_work_size - at);
}

/* (W10 P2a) metal_work_lazy=2: the first byte of a work taken back from the pool that is not zero, said with the ivar
 * it is in */
static void
alioth_work_check(Class cls, const unsigned char *bytes, size_t size)
{
	size_t i = 0;

	while (i < size && bytes[i] == 0) {
		i++;
	}
	if (i == size) {
		return;
	}
	unsigned n = 0;
	Ivar *ivars = class_copyIvarList(cls, &n);
	const char *name = "?";
	ptrdiff_t from = 0;

	for (unsigned k = 0; k < n; k++) {
		ptrdiff_t o = ivar_getOffset(ivars[k]);

		if (o <= (ptrdiff_t)i && o >= from) {
			from = o;
			name = ivar_getName(ivars[k]);
		}
	}
	RW_AGAIN("metal_work_lazy=2: a work taken back from the pool has byte %zu (%s + %zu) = 0x%02x where a zeroed one "
	    "has 0; zeroed whole\n", i, i < 8 ? "isa" : name, i - (size_t)from, bytes[i]);
	free(ivars);
}

@implementation AliothMetalWork

+ (id)allocWithZone:(NSZone *)zone
{
	void *bytes = NULL;

	if (self == [AliothMetalWork class] && alioth_work_pool_on()) {
		os_unfair_lock_lock(&alioth_work_lock);
		if (alioth_work_pooled != 0) {
			bytes = alioth_work_pool[--alioth_work_pooled];
		}
		os_unfair_lock_unlock(&alioth_work_lock);
	}
	if (bytes == NULL) {
		__atomic_fetch_add(&alioth_work_counts[1], 1, __ATOMIC_RELAXED);
		return [super allocWithZone:zone];
	}
	__atomic_fetch_add(&alioth_work_counts[0], 1, __ATOMIC_RELAXED);
	/* (2026-12-09, W10 P2a) metal_work_lazy=1: cleared at recycle already (-dealloc); =2 checked first */
	int lazy = alioth_work_lazy();

	if (lazy == 2) {
		alioth_work_check(self, bytes, class_getInstanceSize(self));
	}
	if (lazy != 1) {
		memset(bytes, 0, class_getInstanceSize(self));
		__atomic_fetch_add(&alioth_work_zeroed, class_getInstanceSize(self), __ATOMIC_RELAXED);   /* (W10 P0.3) */
	}
	return objc_constructInstance(self, bytes);
}

/*
 * (the K40's) What a recorded work refers to, kept alive until the work goes: Metal retains whatever a command buffer
 * references until it completes, and applications rely on that -- a pipeline, a texture or a buffer made for one pass
 * and released before -commit. The work held raw pointers, and a commit read a freed pipeline (System Check's
 * metal.view.range, 2026-11-09: -[work->render vertexStreamMask] faulted in objc_msgSend; the test's pipeline, made in
 * an inner block, was released by ARC at its end). The counts bound the arrays, as the run does.
 */
- (void)aliothRetainReferences
{
	if (retainsReferences) {
		return;
	}
	retainsReferences = YES;
	[pipeline retain];
	[render retain];
	[depth retain];
	[splitZS retain];
	[depthStencilState retain];
	[indexBuffer retain];
	keptIndirect = [indirectBuffer retain];
	for (unsigned i = 0; i < colorCount && i < 8; i++) {
		[color[i] retain];
	}
	for (unsigned i = 0; i < vertexBufferCount && i < RW_MAX_BUFFERS; i++) {
		[vertexBuffers[i] retain];
	}
	for (unsigned i = 0; i < count && i < RW_MAX_BUFFERS; i++) {
		[buffers[i] retain];
	}
	for (unsigned i = 0; i < textureCount && i < RW_MAX_BUFFERS; i++) {
		[textures[i] retain];
	}
	for (unsigned i = 0; i < samplerCount && i < RW_MAX_BUFFERS; i++) {
		[samplers[i] retain];
	}
	for (unsigned i = 0; i < vertexTextureCount && i < RW_MAX_BUFFERS; i++) {
		[vertexTextures[i] retain];
	}
	for (unsigned i = 0; i < vertexSamplerCount && i < RW_MAX_BUFFERS; i++) {
		[vertexSamplers[i] retain];
	}
}

/* (11-19) The same objects, kept by the command buffer once each (struct alioth_keep says why); nothing to let go here. */
- (void)aliothKeepReferencesIn:(struct alioth_keep *)keep
{
	if (retainsReferences || keptByBuffer) {
		return;
	}
	keptByBuffer = YES;
	alioth_keep(keep, pipeline);
	alioth_keep(keep, render);
	alioth_keep(keep, depth);
	alioth_keep(keep, splitZS);
	alioth_keep(keep, depthStencilState);
	alioth_keep(keep, indexBuffer);
	alioth_keep(keep, indirectBuffer);      /* (read at the run and cleared then: the buffer's keep outlives that) */
	for (unsigned i = 0; i < colorCount && i < 8; i++) {
		alioth_keep(keep, color[i]);
	}
	for (unsigned i = 0; i < vertexBufferCount && i < RW_MAX_BUFFERS; i++) {
		alioth_keep(keep, vertexBuffers[i]);
	}
	for (unsigned i = 0; i < count && i < RW_MAX_BUFFERS; i++) {
		alioth_keep(keep, buffers[i]);
	}
	for (unsigned i = 0; i < textureCount && i < RW_MAX_BUFFERS; i++) {
		alioth_keep(keep, textures[i]);
	}
	for (unsigned i = 0; i < samplerCount && i < RW_MAX_BUFFERS; i++) {
		alioth_keep(keep, samplers[i]);
	}
	for (unsigned i = 0; i < vertexTextureCount && i < RW_MAX_BUFFERS; i++) {
		alioth_keep(keep, vertexTextures[i]);
	}
	for (unsigned i = 0; i < vertexSamplerCount && i < RW_MAX_BUFFERS; i++) {
		alioth_keep(keep, vertexSamplers[i]);
	}
}

- (void)dealloc
{
	if (retainsReferences) {
		[pipeline release];
		[render release];
		[depth release];
		[splitZS release];
		[depthStencilState release];
		[indexBuffer release];
		[keptIndirect release];
		for (unsigned i = 0; i < colorCount && i < 8; i++) {
			[color[i] release];
		}
		for (unsigned i = 0; i < vertexBufferCount && i < RW_MAX_BUFFERS; i++) {
			[vertexBuffers[i] release];
		}
		for (unsigned i = 0; i < count && i < RW_MAX_BUFFERS; i++) {
			[buffers[i] release];
		}
		for (unsigned i = 0; i < textureCount && i < RW_MAX_BUFFERS; i++) {
			[textures[i] release];
		}
		for (unsigned i = 0; i < samplerCount && i < RW_MAX_BUFFERS; i++) {
			[samplers[i] release];
		}
		for (unsigned i = 0; i < vertexTextureCount && i < RW_MAX_BUFFERS; i++) {
			[vertexTextures[i] release];
		}
		for (unsigned i = 0; i < vertexSamplerCount && i < RW_MAX_BUFFERS; i++) {
			[vertexSamplers[i] release];
		}
	}
	/* (the K40's, 11-16) back to the pool (+allocWithZone: says why), or freed as NSObject's -dealloc would */
	if (object_getClass(self) == [AliothMetalWork class] && alioth_work_pool_on()) {
		BOOL kept = NO;

		objc_destructInstance(self);
		/* (2026-12-09, W10 P2a) metal_work_lazy: cleared here, up to what it used, not whole when taken back */
		if (alioth_work_lazy() != 0) {
			__atomic_fetch_add(&alioth_work_zeroed, alioth_work_clear_used(self), __ATOMIC_RELAXED);
		}
		os_unfair_lock_lock(&alioth_work_lock);
		if (alioth_work_pooled < sizeof(alioth_work_pool) / sizeof(alioth_work_pool[0])) {
			alioth_work_pool[alioth_work_pooled++] = self;
			kept = YES;
		}
		os_unfair_lock_unlock(&alioth_work_lock);
		if (!kept) {
			free(self);
		}
		return;
	}
	[super dealloc];
}

@end

/*
 * THE SLOT EVERY COMMAND BUFFER TAKES FROM THE QUEUE, AND WHY IT HAS TO BE GIVEN BACK.
 *
 * -[_MTLCommandBuffer initWithQueue:retainedReferences:synchronousDebugMode:] -- the
 * designated initialiser this driver's command buffer calls, because docs/metal.md 10.13
 * says to call the real one -- does this, at 0x181a1ea14 and on:
 *
 *     ldr  x8, [x19, _MTLCommandBuffer._queue]
 *     ldr  x0, [x8, _MTLCommandQueue._commandBufferSemaphore]
 *     mov  x1, #-1                       ; DISPATCH_TIME_FOREVER
 *     bl   dispatch_semaphore_wait
 *
 * and just before it sets _MTLCommandBuffer._needsCommandBufferSemaphoreSignal to 1. The
 * semaphore is made in -[_MTLCommandQueue initWithDevice:descriptor:] (0x181a1d1fc), which
 * reads maxCommandBufferCount off the descriptor (0x181a1d268) and refuses zero; the
 * default for MTLCommandQueueDescriptor is 64. Every ivar name above is the cache's own
 * (`ipsw dyld a2s`: OBJC_IVAR_$__MTLCommandQueue._commandBufferSemaphore,
 * OBJC_IVAR_$__MTLCommandBuffer._needsCommandBufferSemaphoreSignal), not a guess.
 *
 * So each command buffer takes one of 64 slots AND OWES A SIGNAL -- that ivar is Apple's
 * own name for the debt. In Apple's driver something on the completion path pays it. This
 * driver has no completion path at all: it overrides -commit and -waitUntilCompleted and
 * never calls -enqueueCommandBuffer:, -commitCommandBuffer:wake: or any of the rest, so
 * nothing in Metal will ever pay it for us. The 65th -commandBuffer then waits for ever.
 *
 * MEASURED, not reasoned: logs/114823-run.log. A test that made 64 command buffers (one
 * per shader of an 8x8 mosaic) blocked on the 65th inside -[MTLCommandQueue commandBuffer]
 * and stayed blocked for four minutes, with a heartbeat thread proving the process alive.
 * It is not a test bug: an application makes a command buffer per frame, so this driver
 * would hang anything that drew for a couple of seconds.
 *
 * The debt is paid at -commit, and that is a choice with a reason. Metal holds the slot
 * until the buffer completes; here -commit IS the completion -- the recorded work runs
 * inside it and -waitUntilCompleted only fences -- so holding it any longer would throttle
 * an application for a wait this driver does not have. A buffer that is never committed
 * pays at -dealloc instead, which is the case Apple's flag exists for.
 *
 * Both are done through the runtime by ivar NAME, and a name that is not there is said out
 * loud rather than worked around: on an iOS whose Metal keeps this differently, the right
 * answer is to find out, not to run with a queue that silently blocks at 64.
 */
static dispatch_semaphore_t
alioth_queue_semaphore(id queue)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandQueue");

		looked = YES;
		ivar = base != Nil ? class_getInstanceVariable(base, "_commandBufferSemaphore")
				   : NULL;
		if (ivar == NULL) {
			rw_print("_MTLCommandQueue has no "
			         "_commandBufferSemaphore in this Metal, so the slot every "
			         "command buffer takes cannot be given back and this queue "
			         "will block on its maxCommandBufferCount'th buffer\n");
		}
	}
	return ivar != NULL ? (dispatch_semaphore_t)object_getIvar(queue, ivar) : nil;
}

/* Where a queue's completion queue lives: Apple's own _MTLCommandQueue._completionQueue,
 * found by NAME for the same reason the semaphore above is -- the base class already has
 * the getter for it, and a second copy in this file would mean a queue built from a
 * descriptor that carried one reading back as nil. A Metal without the ivar is said out
 * loud once and falls back to this driver's own field. */
static Ivar
alioth_completion_ivar(void)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandQueue");

		looked = YES;
		ivar = base != Nil ? class_getInstanceVariable(base, "_completionQueue") : NULL;
		if (ivar == NULL) {
			rw_print("_MTLCommandQueue has no _completionQueue in this "
			         "Metal, so -setCompletionQueue: keeps the queue in this driver's "
			         "own field instead of the one Apple's getter reads\n");
		}
	}
	return ivar;
}

/* Apple's own "this buffer still owes a signal" flag, cleared when we pay, so that its
 * bookkeeping and ours cannot disagree about a debt that has been settled. */
static void
alioth_clear_semaphore_debt(id commandBuffer)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		Class base = objc_getClass("_MTLCommandBuffer");

		looked = YES;
		ivar = base != Nil ?
		    class_getInstanceVariable(base, "_needsCommandBufferSemaphoreSignal") : NULL;
	}
	if (ivar != NULL) {
		*(unsigned char *)((char *)commandBuffer + ivar_getOffset(ivar)) = 0;
	}
}

/* (2026-12-10, W11 A1, metal_wait_batch=1) a buffer flushed with a fence and waiting to be seen done: its fence, the device
 * it was flushed on, whether it ends a batch, and what is left of its completion once the fence is waited for */
struct alioth_await {
	void *fence;
	struct rwa_device *device;
	BOOL cut;
	void (^complete)(int waited, const char *why, uint64_t end);      /* copied to the heap; let go once called */
};

@implementation AliothMetalCommandQueue {
	/* (2026-12-10, W11 A1, metal_wait_batch=1) buffers flushed and not yet completed, in commit order; a drain of them is
	 * on the wait queue (-aliothAwait:device:cut:then:) */
	struct alioth_await *_awaits;
	unsigned _awaitCount, _awaitRoom;
	BOOL _awaitDraining;
	os_unfair_lock _awaitLock;
	AliothMetalDevice *_owner;
	NSUInteger _outstanding;        /* buffers of this queue that still hold a slot */
	NSUInteger _made, _returned;
	/* What <MTLCommandQueueSPI> keeps about a queue and this driver cannot act on: the
	 * two priorities are remembered so that a caller reading back what it set is not
	 * lied to, and -setCompletionQueue: explains the third below. */
	NSUInteger _gpuPriority, _backgroundGPUPriority;
	dispatch_queue_t _completionQueue;   /* only used when Apple's own ivar is missing */
	dispatch_queue_t _waitQueue;         /* (the K40's) where this queue's buffers wait for the GPU, in order */
	NSMutableArray *_order;              /* (the K40's) buffers enqueued and not yet run, in enqueue order */
	BOOL _draining;                      /* (the K40's) a thread is running them (-aliothCommitInOrder:) */
	dispatch_queue_t _runQueue;          /* (the K40's, 11-17) metal_run_thread=1: where they run instead */
	dispatch_queue_t _submissionQueue;   /* (12-06) -setSubmissionQueue:'s, kept and not submitted from */
}

- (instancetype)initWithAliothDevice:(AliothMetalDevice *)device descriptor:(id)descriptor
{
	/* The initialiser IOGPUMetalCommandQueue itself sends to super (0x1ec16dabc). The
	 * descriptor is not optional: the base validates it at its own line 137 and the first
	 * version of this passed nil and was killed by that assertion. */
	self = [super initWithDevice:device descriptor:descriptor];
	if (self == nil) {
		return nil;
	}
	_owner = device;
	/* Said at birth and once: this number is how many command buffers may exist at a
	 * time before -commandBuffer blocks, and until this driver returned the slot it was
	 * also how many this process could ever make. */
	rw_print("this queue takes %lu command buffers at a time "
	         "(maxCommandBufferCount), and each one waits on the queue's semaphore in "
	         "-[_MTLCommandBuffer initWithQueue:...]; this driver gives the slot back at "
	         "-commit%s\n", (unsigned long)[self maxCommandBufferCount],
	         alioth_queue_semaphore(self) != nil ? "" :
	         ", EXCEPT that the semaphore was not found and it cannot");
	return self;
}

- (id)device { return _owner; }

/* What the queue itself thinks, for a test that wants the number rather than the
 * inference: how many command buffers of this queue still hold one of those slots. */
- (NSUInteger)aliothOutstandingCommandBuffers { return _outstanding; }
- (NSUInteger)aliothCommandBuffersMade        { return _made; }

- (void)aliothTookSlot
{
	_outstanding++;
	_made++;
}

- (void)aliothReturnedSlot
{
	if (_outstanding > 0) {
		_outstanding--;
	}
	_returned++;
}

- (id)commandBuffer
{
	return [[[AliothMetalCommandBuffer alloc] initWithAliothQueue:self] autorelease];
}

- (id)commandBufferWithUnretainedReferences
{
	return [self commandBuffer];
}

- (void)insertDebugCaptureBoundary { }

/*
 * THE TWO METHODS THE SYSTEM NAMED, AND WHAT THEY REALLY ARE.
 *
 * With metal=1 and launchd running, backboardd and mediaserverd sent this queue
 * -setGPUPriority: 58 times and -setCompletionQueue: 30 times in a hundred seconds, and
 * every one of them killed the daemon that sent it (logs/130132-run.log). Neither is in any
 * public header: both are required members of <MTLCommandQueueSPI>, which is declared in
 * AGXMetalA11.bundle and therefore does not exist in any process on this phone -- so
 * objc_getProtocol cannot be asked what this class owes, and the list was read out of the
 * cache instead (tools/metal/protometh.py, tools/metal/owes.py).
 *
 * -setGPUPriority: (B24@0:8Q16 -- NSUInteger in, BOOL out) is NOT bookkeeping.
 * -[IOGPUMetalCommandQueue setGPUPriority:] (0x1ec174cb8) calls _validateGPUPriority
 * (0x1ec178f74) and then -_setGPUPriority:backgroundPriority: (0x1ec178eec), which packs
 * the foreground and background numbers into a three-word request and hands it to the
 * kernel's own command-queue object (_IOGPUCommandQueueSetPriorityAndBackground); only if
 * the kernel accepts does it write the two ivars that -getGPUPriority reads back. So the
 * number is read by the GPU's scheduler, and the ivar is just a cache of what the scheduler
 * agreed to. The validation is worth copying exactly: anything above 5 is refused and 3 is
 * refused for a foreground queue -- "priority (%d) is not valid for foreground" is the
 * cache's own string -- and it only REPORTS, it does not stop the call, which is why
 * Apple's BOOL is the kernel's answer and not the validator's.
 *
 * This driver has one ring and one priority. Every command buffer goes to the kernel's
 * single msm ring in the order it was committed, and there is no second queue to be ahead
 * of; so there is nothing here to tell, and the honest answer is to remember the number,
 * report it back, and say once that it changes nothing.
 */
- (BOOL)setGPUPriority:(NSUInteger)priority
{
	if (priority > 5 || priority == 3) {
		RW_ONCE("GPU priority %lu is outside what Apple's own "
			"_validateGPUPriority allows (0..5, and 3 is the background-only "
			"one); it is remembered as asked, like Apple's own path, which "
			"reports such a value and carries on\n", (unsigned long)priority);
	}
	RW_ONCE("a GPU priority of %lu was asked for; this driver has one ring "
		"and one priority, so the number is remembered and reported back but nothing "
		"schedules by it\n", (unsigned long)priority);
	_gpuPriority = priority;
	return YES;
}

/* The offset is a place WITHIN a priority band (Apple's second argument is an unsigned
 * short, S24 in the encoding). With one ring there is no band to be placed in. */
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	if (offset != 0) {
		RW_ONCE("a GPU priority offset of %u is ignored: this driver has "
			"one ring, so a place inside a priority band means nothing here\n",
			(unsigned)offset);
	}
	return [self setGPUPriority:priority];
}

/* The background priority is the one a queue gets while its process is not frontmost. Same
 * answer, kept separately so that the two reads do not lie about each other. */
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority
{
	RW_ONCE("a background GPU priority of %lu was asked for; remembered, "
		"not honoured, for the same reason as the foreground one\n",
		(unsigned long)priority);
	_backgroundGPUPriority = priority;
	return YES;
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	(void)offset;
	return [self setBackgroundGPUPriority:priority];
}

- (NSUInteger)getGPUPriority           { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundGPUPriority; }

/*
 * -setCompletionQueue: (v24@0:8@16) names the dispatch queue on which this command queue
 * delivers what finishes. -[IOGPUMetalCommandQueue setCompletionQueue:] (0x1ec178e88)
 * releases the queue it held, retains the new one into _MTLCommandQueue._completionQueue --
 * the ivar the base class already has a getter for -- and re-targets the queue's own
 * dispatch source at it (0x1ec1765e8), so that every command buffer's completion handler
 * runs there instead of on whichever thread the kernel's notification arrived on. That is
 * exactly why backboardd sets one: a completion handler that runs on a daemon's render
 * thread is a completion handler that can stall a frame.
 *
 * So this one is SERVED, not declined: the queue is kept, and -[AliothMetalCommandBuffer
 * commit] delivers the scheduled and completed handlers on it (see the note there -- before
 * this they ran inline, at the moment they were added, which is before the work they are
 * about). It is kept in Apple's ivar rather than in one of ours so that a queue built from
 * a descriptor that already carried a completion queue (there is a
 * -[MTLCommandQueueDescriptorInternal setCompletionQueue:]) reads back as what it is; the
 * retain is balanced by -[_MTLCommandQueue dealloc], the ivar's owner.
 */
- (void)setCompletionQueue:(dispatch_queue_t)queue
{
	Ivar ivar = alioth_completion_ivar();
	dispatch_queue_t held = ivar != NULL ?
	    (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;

	if (held == queue) {
		return;
	}
	[queue retain];
	[held release];
	if (ivar != NULL) {
		object_setIvar(self, ivar, queue);
	} else {
		_completionQueue = queue;
	}
}

/* What this driver reads when it has something to deliver. Not an override of -completionQueue
 * (the base class's getter reads the same ivar): this is here for the Metal where that ivar
 * is not, so that one missing ivar does not quietly send every handler to the wrong thread. */
- (dispatch_queue_t)aliothCompletionQueue
{
	Ivar ivar = alioth_completion_ivar();

	return ivar != NULL ? (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;
}

/*
 * (2026-12-06, R-9 G2) -setSubmissionQueue: is the third queue CoreAnimation's new_metal_context hands a
 * command queue (com.apple.coreanimation.mtl_submission), after the priorities and -setCompletionQueue:. Apple's base
 * (-[_MTLCommandQueue setSubmissionQueue:], 0x181a42bfc) is not bookkeeping either: it cancels the queue's
 * _commandQueueEventSource, puts the given queue in place of _commandQueueDispatch and makes a new event source on it
 * whose handler runs -_submitAvailableCommandBuffers -- the submission machinery of Apple's -commit, which no buffer of
 * this driver goes through (they run on -aliothRunQueue, in enqueue order: -aliothCommitInOrder:). So the queue is kept,
 * said once, and nothing is submitted from it; Apple's ivars stay as -initWithDevice:descriptor: made them. No getter:
 * _MTLCommandQueue has none, and QuartzCore sends none.
 */
- (void)setSubmissionQueue:(dispatch_queue_t)queue
{
	@synchronized (self) {
		if (queue != _submissionQueue) {
			[queue retain];
			[_submissionQueue release];
			_submissionQueue = queue;
		}
	}
	RW_ONCE("a submission queue was named for a command queue; kept, not used: this driver's command buffers run "
		"on its own serial queue, in enqueue order\n");
}

/*
 * (2026-12-06, R-9 G1) -[_MTLCommandQueue submitCommandBuffer:] (0x181a35664) dispatch_syncs onto _commandQueueDispatch
 * and submits what Apple's -commitCommandBuffer:wake: left in _pendingQueue, which for this driver's buffers is nothing.
 * Its two senders in Metal, -[_MTLCommandBuffer commitAndWaitUntilSubmitted] and its ...WithDeadline:, are answered by
 * AliothMetalCommandBuffer now; anything else that sends it gets this driver's meaning: the buffer's run waited for, and
 * YES when it was committed (an uncommitted buffer is not submitted, and waiting for it would be for ever).
 */
- (BOOL)submitCommandBuffer:(id)buffer
{
	if (![buffer isKindOfClass:[AliothMetalCommandBuffer class]]) {
		RW_ONCE("-submitCommandBuffer: with a command buffer that is not this driver's (%s): NO\n",
			buffer != nil ? class_getName(object_getClass(buffer)) : "nil");
		return NO;
	}
	if (![(AliothMetalCommandBuffer *)buffer aliothCommitted]) {
		return NO;
	}
	[buffer waitUntilScheduled];
	return YES;
}

/* (the K40's) One serial queue per command queue, made when first wanted: its buffers' GPU waits and completed
 * handlers run there one after another, which is Metal's promise -- a queue's buffers complete in commit order.
 * (2026-12-06, the idea of oosexgang/hakios-xnu-kernel common 529d602e: "metal: the completion waiter at the
 * user-interactive class") The queue had no class of its own: its waits usually inherit the run queue's
 * user-interactive class, but not when a buffer is committed at a lower class or with metal_run_thread=0, and then a
 * completion -- the next drawable for an app that waits on it -- can sit behind busier threads (upstream saw completions
 * held 150-350 ms under load). Boot-arg metal_wait_qos=1: the queue made at the user-interactive class; 0 (the default
 * for now): as before. */
- (dispatch_queue_t)aliothWaitQueue
{
	static int wait_qos = -1;

	if (wait_qos < 0) {
		char args[1100] = "";
		size_t len = sizeof(args) - 1;

		wait_qos = sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "metal_wait_qos=1") != NULL;
		if (wait_qos) {
			rw_print("metal_wait_qos=1: command buffers complete on a user-interactive queue\n");
		}
	}
	@synchronized (self) {
		if (_waitQueue == nil) {
			dispatch_queue_attr_t attr = wait_qos ? dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
			    QOS_CLASS_USER_INTERACTIVE, 0) : DISPATCH_QUEUE_SERIAL;

			_waitQueue = dispatch_queue_create("aliothmetal.completion", attr);
		}
		return _waitQueue;
	}
}

/*
 * (the K40's) THE ORDER A QUEUE'S BUFFERS RUN IN: enqueue order, which is Metal's. A buffer takes its place at
 * -enqueue -- or at -commit, which enqueues one that was not -- and runs once it is committed and every buffer before
 * it has run: on the thread that commits the first of them, which then runs the committed ones behind it as well.
 * Until 11-10 each buffer ran at its own -commit. Flutter's Impeller enqueues a frame's buffer on its raster thread,
 * encodes and commits it on a worker, and presents from a "present waiter" buffer made after it -- which ran first
 * here, so every frame of a moving picture was handed to the window server before its drawing had been submitted,
 * and the screen showed black until the picture stood still (Flutter Check, 2026-11-10).
 *
 * A buffer enqueued and never committed holds back the ones after it for good, as in Metal. A handler run by this
 * loop that waits for a later buffer of the same queue to be scheduled would wait for itself.
 */
- (void)aliothEnqueue:(AliothMetalCommandBuffer *)buffer
{
	@synchronized (self) {
		if (_order == nil) {
			_order = [[NSMutableArray alloc] init];
		}
		if ([_order indexOfObjectIdenticalTo:buffer] == NSNotFound) {
			[_order addObject:buffer];
		}
	}
}

/*
 * (the K40's, 11-17) A committed buffer runs on a serial queue of the command queue's own, not on the thread that
 * committed it (boot-arg metal_run_thread=0: on that thread, as until 11-17). Running it -- the recorded draws into the compiler library, the
 * tiles' commands at the flush, the kernel's submit -- was 33% of Flutter's raster thread (psample, round b34), time in
 * which it could have been encoding its next frame; Metal's -commit promises nothing synchronous. The waits already
 * handle a buffer committed and not yet run (-waitUntilScheduled, -waitUntilCompleted wait for _ranGroup), as they had
 * to for one held back behind an earlier, uncommitted buffer.
 */
static BOOL
alioth_run_thread(void)
{
	static dispatch_once_t once;
	static BOOL on = YES;

	/* (11-17: the default since rounds b38/b39 -- Flutter's frame test 111-113 a second against 92-104, its slowest frame
	 * 95-126 ms against 152-187, metal.engine.screen 65.7 against 59.4, screen2 50.3 against 40.6; Metal tab 84 pass,
	 * GPU tab 83/83, Effects tab 17 scenarios at 121.4 a second, Map's Metal self-test drawn. metal_run_thread=0: each
	 * buffer runs on the thread that commits it, as before) */
	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "metal_run_thread=0") != NULL) {
			on = NO;
			rw_print("metal_run_thread=0: command buffers run on the thread that commits them\n");
		}
	});
	return on;
}

- (dispatch_queue_t)aliothRunQueue
{
	@synchronized (self) {
		if (_runQueue == nil) {
			dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
			    QOS_CLASS_USER_INTERACTIVE, 0);

			_runQueue = dispatch_queue_create("aliothmetal.run", attr);
		}
		return _runQueue;
	}
}

- (void)aliothCommitInOrder:(AliothMetalCommandBuffer *)buffer
{
	if (alioth_run_thread()) {
		BOOL start = YES;

		/*
		 * (2026-12-10, W11 A1) metal_few_hops=1: no block when the run queue's drain is running -- it takes this buffer
		 * in its turn. Decided under the lock the drain ends under: it ends (-aliothDrainInOrder: _draining NO) only
		 * after seeing the list's head not committed or no head, and this buffer was committed (-commit) and is in the
		 * list before the lock is taken here, so a drain seen running cannot miss it; one seen ended gets the block.
		 */
		if (alioth_w11.few_hops) {
			@synchronized (self) {
				[self aliothEnqueue:buffer];
				start = !_draining;
			}
		} else {
			[self aliothEnqueue:buffer];
		}
		if (start) {
			alioth_sw_count(SW_RUN_HOP, 1);
			/* (the block keeps this queue, and the buffer is in _order, which keeps it, until it has run) */
			dispatch_async([self aliothRunQueue], ^{
				[self aliothDrainInOrder];
			});
		}
		return;
	}
	[self aliothEnqueue:buffer];
	[self aliothDrainInOrder];
}

/* the queue's committed buffers, run in enqueue order, by whichever thread got here first (-aliothCommitInOrder:) */
- (void)aliothDrainInOrder
{
	@synchronized (self) {
		if (_draining) {
			return;         /* (the thread running this queue's buffers comes to it in its turn) */
		}
		_draining = YES;
	}
	for (;;) {
		AliothMetalCommandBuffer *next;

		@synchronized (self) {
			if ([_order count] == 0 || ![[_order objectAtIndex:0] aliothCommitted]) {
				_draining = NO;
				return;
			}
			next = [[_order objectAtIndex:0] retain];
			[_order removeObjectAtIndex:0];
		}
		[next aliothRun];
		[next release];
	}
}

/*
 * (2026-12-10, W11 A1) metal_wait_batch=1: THE BUFFERS' WAITS FOR THE GPU, BATCHED. Without the switch each buffer puts a
 * block of its own on the wait queue that waits for its own fence -- a queue hop per buffer, and a WAIT_FENCE call into
 * the kernel for each one the GPU has not passed yet. With it a flushed buffer goes on this list, and a drain on the wait
 * queue -- put there only when none is there already -- takes the whole list, waits ONCE for the newest fence in it, and
 * then completes the buffers in commit order, each with the wait for its own fence as before (-aliothAwaitBatch:), which
 * by then freedreno answers from the GPU's fence word in memory without calling the kernel: each buffer's status and
 * error are still its own fence's. Sound because there is one ring and it runs in order: HakiosGPU puts every client's
 * submissions on the one ring, its fences one sequence (hakios_gpu_last(); a submit queue's priority is not kept), so the
 * newest fence passed means every one before it was reached. The price: a buffer is told complete when the newest of its
 * batch is, up to that one's GPU time later -- so a buffer whose presents wait for its GPU (metal_present_after_gpu=1)
 * ends its batch (`cut`). Completed handlers, -waitUntilCompleted and the events keep their order and promises.
 */
- (void)aliothAwait:(void *)fence device:(struct rwa_device *)device cut:(BOOL)cut
	       then:(void (^)(int waited, const char *why, uint64_t end))complete
{
	void (^kept)(int, const char *, uint64_t) = [complete copy];
	BOOL start;

	os_unfair_lock_lock(&_awaitLock);
	if (_awaitCount == _awaitRoom) {
		unsigned room = _awaitRoom != 0 ? _awaitRoom * 2 : 8;
		struct alioth_await *grown = hm_realloc(11792, _awaits, room * sizeof(*grown));

		if (grown == NULL) {
			rw_print("out of memory for the list of command buffers waiting for the GPU\n");
			abort();
		}
		_awaits = grown;
		_awaitRoom = room;
	}
	_awaits[_awaitCount++] = (struct alioth_await) { .fence = fence, .device = device, .cut = cut, .complete = kept };
	start = !_awaitDraining;
	_awaitDraining = YES;
	os_unfair_lock_unlock(&_awaitLock);
	if (start) {
		alioth_sw_count(SW_HOP, 1);
		/* (the block keeps this queue until the list is empty) */
		dispatch_async([self aliothWaitQueue], ^{
			[self aliothAwaitDrain];
		});
	}
}

/* (W11 A1) on the wait queue: the list taken whole, again and again, until it is found empty under its lock */
- (void)aliothAwaitDrain
{
	for (;;) {
		struct alioth_await *batch;
		unsigned count, room;

		os_unfair_lock_lock(&_awaitLock);
		if (_awaitCount == 0) {
			_awaitDraining = NO;
			os_unfair_lock_unlock(&_awaitLock);
			return;
		}
		batch = _awaits;
		count = _awaitCount;
		room = _awaitRoom;
		_awaits = NULL;
		_awaitCount = _awaitRoom = 0;
		os_unfair_lock_unlock(&_awaitLock);
		[self aliothAwaitBatch:batch count:count];
		/* (the array kept for the next batch when no other was made meanwhile) */
		os_unfair_lock_lock(&_awaitLock);
		if (_awaits == NULL) {
			_awaits = batch;
			_awaitRoom = room;
			batch = NULL;
		}
		os_unfair_lock_unlock(&_awaitLock);
		hm_free(batch);
	}
}

/* (W11 A1) one batch, in commit order: each run of it up to a `cut` waited for at its newest, then completed in order */
- (void)aliothAwaitBatch:(struct alioth_await *)batch count:(unsigned)count
{
	unsigned first = 0;

	while (first < count) {
		unsigned last = first;
		char why[512] = { 0 };

		while (last + 1 < count && !batch[last].cut) {
			last++;
		}
		int waited = alioth_fence_wait(batch[last].device, batch[last].fence, why, sizeof(why));
		uint64_t end = mach_absolute_time();

		for (unsigned i = first; i < last; i++) {
			char own[512] = { 0 };
			int w = alioth_fence_wait(batch[i].device, batch[i].fence, own, sizeof(own));

			alioth_sw_count(SW_BATCHED, 1);
			batch[i].complete(w, own, w == 0 ? end : mach_absolute_time());
			[batch[i].complete release];
		}
		batch[last].complete(waited, why, end);
		[batch[last].complete release];
		first = last + 1;
	}
}

- (void)dealloc
{
	/* (W11 A1: empty by now -- the drain's block keeps this queue until it is) */
	hm_free(_awaits);
	/* Only the copy this driver keeps itself: the one in Apple's ivar belongs to
	 * -[_MTLCommandQueue dealloc], and releasing it twice would be worse than leaking
	 * one dispatch queue in the Metal where that dealloc does not. */
	[_completionQueue release];
	[_submissionQueue release];
	if (_waitQueue != nil) {
		dispatch_release(_waitQueue);
	}
	if (_runQueue != nil) {
		dispatch_release(_runQueue);
	}
	[_order release];
	[super dealloc];
}

@end

/*
 * MTLCommandBufferStatus, AND WHAT A LOG FROM BEFORE THIS CHANGE SAYS.
 *
 * These are Metal's own numbers (MTLCommandBuffer.h): NotEnqueued 0, Enqueued 1, Committed 2,
 * Scheduled 3, Completed 4, Error 5. -[MTLCommandBuffer status] is how real code decides that a
 * buffer is done, so they are not cosmetic.
 *
 * Until 2026-10-21 this file answered 3 for committed, 4 for scheduled and 6 for completed -- and
 * 6 is not a status at all. Under those numbers an application comparing with
 * MTLCommandBufferStatusCompleted (4) saw completion the moment -commit returned, BEFORE the GPU
 * fence of -waitUntilCompleted was paid, and after the fence it saw a number Metal does not
 * define. Error was 5 by coincidence and has not moved.
 *
 * Every boot log under logs/ was written by the old numbering and none of them is going to be
 * regenerated, so those numbers have to be DATED rather than reinterpreted. That is what the
 * banner in -initWithAliothQueue: below is for: it names the numbering of the log that carries
 * it, and it is printed out of these constants, so the line cannot drift from what -status
 * answers. A log without that line is older than this change, and in it "status 6" is this
 * completion, "status 4" is a buffer that was only submitted, and 2 and 3 do not occur at all.
 * That is the rule tools/air/metalcheck.py reads a log by, and the measurement that makes it
 * safe: over all 141 logs in logs/ the only statuses the test ever printed are 5 (128 times) and
 * 6 (990 times) -- never 4.
 *
 * One file more keys on the old numbers and is NOT part of this change: userland/src/
 * metal_drv_test.m compares [cmd status] with the literal 6 in five places (its lines 1200, 1526,
 * 2041, 2293, 2795) and prints the literal "status 6" in a sixth (2308). Until those move, a boot
 * with this driver has the test calling every completed buffer a failure: the sweep prints
 * "drvtest: drawall <name> status 4" with nothing after it and reads back no pixel, and the single
 * draw returns before its own readback. metalcheck.py names that shape when it sees it.
 */
enum {
	RW_CB_NOT_ENQUEUED = 0,
	RW_CB_ENQUEUED     = 1,
	RW_CB_COMMITTED    = 2,
	RW_CB_SCHEDULED    = 3,
	RW_CB_COMPLETED    = 4,
	RW_CB_ERROR        = 5,
};

/*
 * (2026-12-06, R-9 S0) ca_metal=1, this device in backboardd's compositor (the end of this file). Armed once the device is
 * registered there, and only there: then -commit counts command buffers, which is how the strike file learns that the
 * compositor works, and -commitAndWaitUntilSubmitted bounds its wait, which turns a hang into a strike.
 */
#define CA_METAL_STRIKES        "/private/var/tmp/ca_metal.strikes"
#define CA_METAL_STRIKE_LIMIT   2       /* at this many, not registered: OpenGL ES */
#define CA_METAL_ALIVE_S        30      /* the strikes are cleared after this long alive ... */
#define CA_METAL_ALIVE_BUFFERS  300     /* ... and this many command buffers committed */
#define CA_METAL_HANG_S         10      /* a compositor's buffer not run after this long: abort, a strike */
static BOOL alioth_ca_metal_armed;
static uint64_t alioth_ca_metal_buffers;
static void alioth_ca_metal_hung(void) __attribute__((noreturn));
/*
 * (2026-12-12, S2.0 b) THE FALLBACK DRILL, boot-arg ca_metal_drill=crash|hang|waithang with ca_metal=1 (off by default):
 * the compositor on Metal is made to fail on purpose, so that strikes -> OpenGL ES is seen to work end to end before it
 * is trusted (research s23 sec. 5, S2.2 step 1). Read when the device is registered (alioth_ca_metal_backboardd); acts
 * only while armed, so the start that finds the strikes at the limit composites with OpenGL ES undisturbed.
 *   crash     backboardd ends (abort) at its CA_METAL_DRILL_BUFFER-th command buffer on Metal (-commit)
 *   hang      the first -commitAndWaitUntilSubmitted never commits and never returns: what the render watchdog
 *             (inject.c ca_metal_watchdog=S) is for; if nothing has ended the process after CA_METAL_DRILL_HANG_S the
 *             drill aborts it itself and says that the watchdog did not
 *   waithang  the first -commitAndWaitUntilSubmitted waits for its buffer without committing it: the driver's own bound
 *             (CA_METAL_HANG_S, alioth_ca_metal_hung) is what ends it
 * Each says what it does in a "ca_metal_drill=..." line when it fires.
 */
enum { CA_DRILL_NONE, CA_DRILL_CRASH, CA_DRILL_HANG, CA_DRILL_WAITHANG };
#define CA_METAL_DRILL_BUFFER   10
#define CA_METAL_DRILL_HANG_S   30
static int alioth_ca_metal_drill;
static int alioth_ca_metal_drill_fired;

@implementation AliothMetalCommandBuffer {
	AliothMetalCommandQueue *_queue;
	NSMutableArray *_work;
	NSError *_error;
	NSUInteger _status;
	BOOL _owesSlot;                 /* this buffer holds one of the queue's slots */
	NSMutableArray *_scheduled, *_completed;   /* handler blocks, copied to the heap */
	NSUInteger _protectionOptions;  /* what the window server asked for; see -setProtectionOptions: */
	dispatch_group_t _done;         /* (the K40's) left when the GPU wait off this thread is over */
	uint64_t _created;              /* (the K40's) mach time it was made, for metal_stats=1 */
	NSMutableArray *_signals;       /* (the K40's) its events' signals, set once the GPU has finished it */
	/* (the K40's) mach times: -commit began and its work was flushed (kernelStart/EndTime); the GPU took it -- after
	 * the flush and the queue's buffer before, its one ring being in order -- and was seen done (GPUStart/EndTime) */
	uint64_t _kernelStart, _kernelEnd, _gpuStart, _gpuEnd;
	uint64_t _gpuOwnStart, _gpuOwnEnd;      /* (2026-12-22, metal_gpu_times=1) the GPU's own, mach; 0: none */
	unsigned _submitMark;                   /* ... and the process's last kernel submission when it began */
	/* (the K40's) -commit was called; it has run (-aliothRun: its work submitted, scheduled handlers delivered);
	 * _ranGroup is left once when it has, for -waitUntilScheduled (the queue's enqueue order decides when) */
	BOOL _committed, _ran;
	dispatch_group_t _ranGroup;
	/* (the K40's, 11-16) -setBytes:'s upload area: the buffer being filled, how far, its size, and every one made */
	id _upload;
	NSUInteger _uploadUsed, _uploadSize;
	NSMutableArray *_uploads;
	char *_uploadBase;              /* (11-16) _upload's contents, and the lock the area is filled under */
	os_unfair_lock _uploadLock;
	/* (the K40's, 11-16) render passes made on it; the visibility step whose query runs now (-aliothQueryStep:) */
	unsigned _passes;
	AliothMetalQuery *_activeQuery;
	BOOL _queriesBegun;             /* (2026-12-10, W11 A1) a query of its was begun (-aliothQueryStep:): results to read */
	struct alioth_keep _keep;       /* (11-19) what its works refer to, kept once each until it goes */
	/* (12-09, W9 A3.2) metal_nocopy=1: the mirrors its works name (retained), whether each may be written, and the serial
	 * its run took (AliothMirror) */
	id *_mirrorUses;
	BOOL *_mirrorWrites;
	unsigned _mirrorCount, _mirrorRoom;
	uint64_t _mirrorRun;
	/* (12-10, W10 P4.2) when a no-copy buffer and a texture over it (or two textures over it) are among them
	 * (_mirrorSync): each entry's family -- the index of its buffer's entry, -1 for none -- and its ALIOTH_MS_* state
	 * through the run (-aliothMirrorStep:); _mirrorStepping: -aliothMirrorNote: marks instead of noting */
	int *_mirrorFamily;
	unsigned char *_mirrorState;
	BOOL _mirrorSync, _mirrorStepping;
}

- (unsigned)aliothNextPass
{
	return ++_passes;
}

/* (the K40's, 11-16) a visibility step at -commit: the query before it in the pass ends, its own begins */
- (void)aliothQueryStep:(AliothMetalQuery *)step
{
	char why[256] = "";
	struct rwa_device *device = [[_queue device] mesaDevice];

	if (_activeQuery != nil) {
		if (mesa.query_end(_activeQuery->query, why, sizeof(why)) != 0) {
			RW_ONCE("a visibility query did not end: %s\n", why);
		}
		_activeQuery = nil;
	}
	/* A later encoder can read this result or reuse this buffer. Waiting
	 * for command-buffer completion gives an intervening blit stale bytes.
	 * query_result(wait=1) flushes the query writer. Keep the asynchronous
	 * completion path when no work follows this pass. */
	if (step && step->endPass && alioth_visibility_pass && step != [_work lastObject]) {
		[self aliothQueriesBack:YES];
	}
	if (step == nil || step->mode == 0 || step->buffer == nil) {
		return;
	}
	if (device == NULL || mesa.query_begin == NULL || mesa.query_end == NULL || mesa.query_result == NULL) {
		RW_ONCE("visibility results asked for, and this compiler library has no occlusion queries\n");
		return;
	}
	step->query = mesa.query_begin(device, step->mode == 1, why, sizeof(why));
	if (step->query == NULL) {
		RW_ONCE("a visibility query did not begin: %s\n", why);
		return;
	}
	_activeQuery = step;
	_queriesBegun = YES;
}

/*
 * Publish finished queries in pass order. A failed buffer discards its remaining queries.
 */
- (void)aliothQueriesBack:(BOOL)write
{
	struct { unsigned pass; id buffer; NSUInteger offset; uint64_t sum; BOOL boolean; } got[64];
	unsigned count = 0;
	char why[256] = "";

	/* (2026-12-10, W11 A1) no query begun, nothing to read or let go: every work of every buffer was sent +class and
	 * -isKindOfClass: here (2.1 % of Flutter Check's Runner) for the few buffers that count visibility. A query exists
	 * only where -aliothQueryStep: began one, which says so -- the same work done, without the walk. */
	if (!_queriesBegun) {
		return;
	}
	_queriesBegun = NO;
	for (id item in _work) {
		if (![item isKindOfClass:[AliothMetalQuery class]] || ((AliothMetalQuery *)item)->query == NULL) {
			continue;
		}
		AliothMetalQuery *q = item;
		uint64_t r = 0;
		int rc = write ? mesa.query_result(q->query, 1, &r, why, sizeof(why)) : -1;

		if (write && rc != 0) {
			RW_ONCE("a visibility result could not be read: %s\n", why);
		}
		mesa.query_destroy(q->query);
		q->query = NULL;
		if (rc != 0) {
			continue;
		}
		unsigned i;

		for (i = 0; i < count && !(got[i].pass == q->pass && got[i].buffer == q->buffer && got[i].offset == q->offset); i++) {
		}
		if (i == count) {
			if (count == sizeof(got) / sizeof(got[0])) {
				RW_ONCE("more than 64 visibility results in one command buffer: the rest are not written\n");
				continue;
			}
			got[count++] = (typeof(got[0])) { .pass = q->pass, .buffer = q->buffer, .offset = q->offset };
		}
		got[i].sum += r;
		got[i].boolean = q->mode == 1;
	}
	for (unsigned i = 0; i < count; i++) {
		char *base = [got[i].buffer respondsToSelector:@selector(contents)] ? (char *)[got[i].buffer contents] : NULL;

		NSUInteger length = base ? [got[i].buffer length] : 0;
		if (base == NULL || got[i].offset % 8 != 0 || got[i].offset > length || length - got[i].offset < 8) {
			RW_ONCE("a visibility result at offset %lu does not fit its buffer (or the buffer has no contents here)\n",
			    (unsigned long)got[i].offset);
			continue;
		}
		*(uint64_t *)(base + got[i].offset) = got[i].boolean ? (got[i].sum != 0) : got[i].sum;
	}
}

/*
 * (the K40's, 11-16) -setBytes: / -setVertexBytes: / -setFragmentBytes: made a buffer of their own at every call -- an
 * allocation of GPU memory and its mapping into the GPU's space each time, for what is usually a few dozen bytes of
 * uniforms per draw. Now the bytes go into an area this command buffer keeps (64 KB first, twice the size each time
 * it fills) at a 256-byte boundary -- the GPU can fetch a constant or storage binding from there -- and the encoder
 * binds that buffer at that offset. The area lives as long as the command buffer, which outlives its work.
 */
- (id)aliothUpload:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset
{
	/* (11-16) an unfair lock, not @synchronized: one is taken at every -setBytes:, and @synchronized looks its lock up
	 * in a table each time (id2data -- Flutter's own @synchronized was 14% of its raster thread, round b10) */
	id upload;

	os_unfair_lock_lock(&_uploadLock);
	NSUInteger at = (_uploadUsed + 255) & ~(NSUInteger)255;

	if (_upload == nil || at + length > _uploadSize) {
		NSUInteger size = _uploadSize != 0 ? _uploadSize * 2 : 65536;

		while (size < length) {
			size *= 2;
		}
		id made = [[self device] newBufferWithLength:size options:0];

		if (made == nil || [made contents] == NULL) {
			[made release];
			os_unfair_lock_unlock(&_uploadLock);
			return nil;
		}
		if (_uploads == nil) {
			_uploads = [[NSMutableArray alloc] init];
		}
		[_uploads addObject:made];
		[made release];
		_upload = made;
		_uploadBase = (char *)[made contents];
		_uploadSize = size;
		at = 0;
	}
	if (bytes != NULL && length != 0) {
		memcpy(_uploadBase + at, bytes, length);
	}
	_uploadUsed = at + length;
	*offset = at;
	upload = _upload;
	os_unfair_lock_unlock(&_uploadLock);
	return upload;
}

/*
 * The window server sends this to every command buffer it makes, and until it was answered the
 * boot of 22 October 01:51 ended it 78 times with
 *
 *   NSInvalidArgumentException: -[AliothMetalCommandBuffer setProtectionOptions:]:
 *   unrecognized selector sent to instance
 *
 * -- an uncaught Objective-C exception out of CA::WindowServer::IOMFBServer::thread_body, which
 * is terminate() and not a refusal we could read.
 *
 * It was missed by owes.py for a reason worth keeping: that tool counts what the PROTOCOLS
 * require, and this pair is declared on a CLASS -- IOGPUMetalCommandBuffer, whose own
 * _protectionOptions ivar it is. Our command buffer descends from _MTLCommandBuffer and not
 * from IOGPU's, so nothing in the chain answers it and nothing in the protocol lists says it is
 * missing. Every selector Apple's own counterpart class declares is a selector a caller may
 * send, and the protocols are only part of that list.
 *
 * The value is kept and not honoured. Protected content means memory the GPU can read and the
 * processor cannot, which this port has nothing to provide: a buffer of ours is ordinary memory
 * on both sides. So a non-zero request says so once rather than being refused -- the window
 * server asks for it on buffers that carry no protected content at all, and refusing would stop
 * a composite that is in no danger.
 */
- (void)setProtectionOptions:(NSUInteger)options
{
	if (options != 0 && _protectionOptions != options) {
		RW_ONCE("a command buffer was asked for protection options %lu, and this "
			"driver has no protected memory to give: the request is kept and not honoured, "
			"because nothing it would protect is protected here either\n",
			(unsigned long)options);
	}
	_protectionOptions = options;
}

- (NSUInteger)protectionOptions
{
	return _protectionOptions;
}

- (instancetype)initWithAliothQueue:(AliothMetalCommandQueue *)queue
{
	/* what IOGPUMetalCommandBuffer sends to super, retained references and no debug mode.
	 * THIS CALL BLOCKS when the queue's semaphore is empty -- see the long note above
	 * AliothMetalCommandQueue -- so by the time it returns, a slot is held and owed. */
	self = [super initWithQueue:queue retainedReferences:YES synchronousDebugMode:NO];
	if (self == nil) {
		return nil;
	}
	_queue = [queue retain];
	_work = [[NSMutableArray alloc] init];
	/* The numbering this log is written in, said once per process and printed out of the
	 * constants that answer -status: a log that does NOT carry this line was written before
	 * the numbers became Metal's, and says committed 3, scheduled 4, completed 6 (see the
	 * note above this class). */
	RW_ONCE("MTLCommandBufferStatus: committed %u, scheduled %u, completed %u, "
		"error %u -- Metal's own numbers; a log without this line was written by the old "
		"ones (committed 3, scheduled 4, completed 6)\n",
		(unsigned)RW_CB_COMMITTED, (unsigned)RW_CB_SCHEDULED,
		(unsigned)RW_CB_COMPLETED, (unsigned)RW_CB_ERROR);
	_status = RW_CB_ENQUEUED;   /* nothing is pending yet */
	_owesSlot = YES;
	[queue aliothTookSlot];
	_created = alioth_stat_now();   /* (W11 A1: read only by metal_stats=1) */
	_ranGroup = dispatch_group_create();
	dispatch_group_enter(_ranGroup);
	return self;
}

/*
 * Give the queue's slot back, exactly once. Called at the end of -commit, where this
 * driver's work is already done, and at -dealloc for a buffer that was never committed --
 * which is the case Apple's _needsCommandBufferSemaphoreSignal exists for and the one that
 * would otherwise lose a slot for the life of the process.
 */
- (void)aliothReturnSlot
{
	dispatch_semaphore_t semaphore;

	if (!_owesSlot) {
		return;
	}
	_owesSlot = NO;
	alioth_clear_semaphore_debt(self);
	[_queue aliothReturnedSlot];
	semaphore = alioth_queue_semaphore(_queue);
	if (semaphore != nil) {
		dispatch_semaphore_signal(semaphore);
	}
}

- (void)dealloc
{
	[self aliothReturnSlot];
	[_work release];
	alioth_keep_release(&_keep);    /* (11-19: after the works, which no longer let go of these themselves) */
	for (unsigned i = 0; i < _mirrorCount; i++) {
		[_mirrorUses[i] release];
	}
	hm_free(_mirrorUses);
	hm_free(_mirrorWrites);
	hm_free(_mirrorFamily);
	hm_free(_mirrorState);
	[_error release];
	[_scheduled release];
	[_completed release];
	[_signals release];
	[_uploads release];
	[_queue release];
	if (_done != nil) {
		dispatch_release(_done);
	}
	if (_ranGroup != nil) {
		if (!_ran) {
			dispatch_group_leave(_ranGroup);        /* (never committed: libdispatch wants a group even) */
		}
		dispatch_release(_ranGroup);
	}
	[super dealloc];
}

- (BOOL)aliothCommitted { return _committed; }

- (id)device       { return [_queue device]; }
- (id)commandQueue { return _queue; }
- (NSUInteger)status { return _status; }
- (NSError *)error { return _error; }
- (BOOL)retainedReferences { return YES; }

- (id)computeCommandEncoder
{
	return [[[AliothMetalComputeEncoder alloc] initWithAliothCommandBuffer:self]
		   autorelease];
}

- (id)renderCommandEncoderWithDescriptor:(id)descriptor
{
	if (descriptor == nil) {
		rw_print("a render pass needs a descriptor\n");
		return nil;
	}
	return [[[AliothMetalRenderEncoder alloc] initWithAliothCommandBuffer:self
								    descriptor:descriptor splitZS:nil]
		   autorelease];
}

/* (the K40's) one pass, several sub-encoders: AliothMetalParallelRenderEncoder (it answered nil) */
- (id)parallelRenderCommandEncoderWithDescriptor:(id)descriptor
{
	if (descriptor == nil) {
		rw_print("a parallel render pass needs a descriptor\n");
		return nil;
	}
	return [[[AliothMetalParallelRenderEncoder alloc] initWithAliothCommandBuffer:self descriptor:descriptor]
		   autorelease];
}

/* The rest of what MTLCommandBuffer requires of a driver. Each declines rather than being
 * absent, for the reason the device's own 44 were answered: a missing selector aborts the
 * caller, and these are the four that were still missing. */
- (id)blitCommandEncoder
{
	return [[[AliothMetalBlitEncoder alloc] initWithAliothCommandBuffer:self] autorelease];
}

- (id)blitCommandEncoderWithDescriptor:(id)descriptor
{
	(void)descriptor;       /* (its sample buffer attachments: no counters here) */
	return [self blitCommandEncoder];
}

- (id)resourceStateCommandEncoder { return nil; }
- (id)accelerationStructureCommandEncoder
{
	(void)alioth_refused(RF_RAY_TRACING, self, _cmd, "ray tracing is not implemented: no encoder (nil)");
	return nil;
}
/* (the K40's) an event's signal or wait, in the command buffer's order (see AliothMetalFence) */
- (void)recordEvent:(id)event value:(uint64_t)value wait:(BOOL)wait
{
	if (![event isKindOfClass:[AliothMetalEvent class]]) {
		RW_ONCE("a command buffer was given an event this driver did not make; it is not signalled or waited for\n");
		return;
	}
	AliothMetalSignal *s = [[AliothMetalSignal alloc] init];

	s->event = [event retain];
	s->value = value;
	s->wait = wait;
	[_work addObject:s];
	[s release];
}

- (void)encodeSignalEvent:(id)event value:(uint64_t)value  { [self recordEvent:event value:value wait:NO]; }
- (void)encodeWaitForEvent:(id)event value:(uint64_t)value { [self recordEvent:event value:value wait:YES]; }

- (id)computeCommandEncoderWithDispatchType:(NSUInteger)type
{
	(void)type;   /* serial and concurrent dispatch are the same here: one queue, in order */
	return [self computeCommandEncoder];
}

- (void)recordWork:(AliothMetalWork *)work
{
	/* (the K40's: what it refers to lives until it has run, as in Metal; 11-19: kept by this buffer, once each) */
	[work aliothKeepReferencesIn:&_keep];
	[_work addObject:work];
}

- (void)recordBlit:(id)blit
{
	[_work addObject:blit];
}

/* the bytes of one texel of the formats the blit path copies between textures; 0: not one of them */
static NSUInteger
alioth_texel_bytes(NSUInteger format)
{
	switch (format) {
	case MTLPixelFormatA8Unorm: case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Unorm_sRGB:
	case MTLPixelFormatR8Snorm: case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint:
	case MTLPixelFormatStencil8:
		return 1;
	case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Unorm_sRGB: case MTLPixelFormatRG8Snorm:
	case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Float: case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint:
	case MTLPixelFormatB5G6R5Unorm: case MTLPixelFormatA1BGR5Unorm: case MTLPixelFormatABGR4Unorm:
	case MTLPixelFormatBGR5A1Unorm: case MTLPixelFormatDepth16Unorm:
		return 2;
	case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatRGBA8Snorm:
	case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRGBA8Sint: case MTLPixelFormatBGRA8Unorm:
	case MTLPixelFormatBGRA8Unorm_sRGB: case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatBGR10A2Unorm:
	case MTLPixelFormatRG11B10Float: case MTLPixelFormatRGB9E5Float: case MTLPixelFormatR32Float:
	case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint: case MTLPixelFormatRG16Float: case MTLPixelFormatRG16Unorm:
	case MTLPixelFormatRG16Uint: case MTLPixelFormatRG16Sint: case MTLPixelFormatDepth32Float:
		return 4;
	case MTLPixelFormatRGBA16Float: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Uint:
	case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRG32Float: case MTLPixelFormatRG32Uint:
	case MTLPixelFormatRG32Sint:
		return 8;
	case MTLPixelFormatRGBA32Float: case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint:
		return 16;
	case ALIOTH_YCBCR8_420_2P:
		/* (2026-12-07, R-9 G3) a texture of this format holds RGBA8 here when metal_ycbcr/ca_metal serves it */
		return alioth_ycbcr_on() ? 4 : 0;
	default:
		return 0;
	}
}

/* (2026-12-23, metal_ds_blit=1) the aspects of Metal's depth and stencil formats: 1 depth, 2 stencil, 3 both; 0 for
 * any other format. (Depth24Unorm_Stencil8 and X24_Stencil8 are macOS's: no texture here has them.) */
static unsigned
alioth_ds_aspects(NSUInteger format)
{
	switch (format) {
	case MTLPixelFormatDepth16Unorm: case MTLPixelFormatDepth32Float:
		return 1;
	case MTLPixelFormatStencil8: case MTLPixelFormatX32_Stencil8:
		return 2;
	case MTLPixelFormatDepth32Float_Stencil8:
		return 3;
	default:
		return 0;
	}
}

/* (2026-12-23) the bytes a texel of one aspect takes in a blit's buffer, as Metal lays it out: a depth of
 * Depth16Unorm 2, any other depth a 4-byte float, a stencil 1 */
static NSUInteger
alioth_ds_aspect_bytes(NSUInteger format, unsigned aspect)
{
	return aspect == 2 ? 1 : format == MTLPixelFormatDepth16Unorm ? 2 : 4;
}

/* a texture's region through the processor, slice by slice of a 3D region: what texture_read/write take is 2D */
static void
alioth_texture_out(id texture, void *bytes, NSUInteger stride, NSUInteger image, MTLOrigin origin, MTLSize size,
    NSUInteger level, NSUInteger slice)
{
	for (NSUInteger z = 0; z < MAX(size.depth, 1); z++) {
		[texture getBytes:(char *)bytes + z * image bytesPerRow:stride bytesPerImage:image
		       fromRegion:MTLRegionMake3D(origin.x, origin.y, origin.z + z, size.width, size.height, 1)
		      mipmapLevel:level slice:slice];
	}
}

static void
alioth_texture_in(id texture, const void *bytes, NSUInteger stride, NSUInteger image, MTLOrigin origin, MTLSize size,
    NSUInteger level, NSUInteger slice)
{
	for (NSUInteger z = 0; z < MAX(size.depth, 1); z++) {
		[texture replaceRegion:MTLRegionMake3D(origin.x, origin.y, origin.z + z, size.width, size.height, 1)
			   mipmapLevel:level slice:slice withBytes:(const char *)bytes + z * image bytesPerRow:stride
			 bytesPerImage:image];
	}
}

/* the next level of a mipmap chain from the one above it, a 2x2 box of each channel byte (8-bit formats only) */
static void
alioth_half_texels(const uint8_t *above, NSUInteger aw, NSUInteger ah, uint8_t *below, NSUInteger bw, NSUInteger bh,
    NSUInteger bpp)
{
	for (NSUInteger y = 0; y < bh; y++) {
		for (NSUInteger x = 0; x < bw; x++) {
			NSUInteger x0 = MIN(2 * x, aw - 1), x1 = MIN(2 * x + 1, aw - 1);
			NSUInteger y0 = MIN(2 * y, ah - 1), y1 = MIN(2 * y + 1, ah - 1);

			for (NSUInteger c = 0; c < bpp; c++) {
				unsigned sum = above[(y0 * aw + x0) * bpp + c] + above[(y0 * aw + x1) * bpp + c] +
				    above[(y1 * aw + x0) * bpp + c] + above[(y1 * aw + x1) * bpp + c];

				below[(y * bw + x) * bpp + c] = (uint8_t)((sum + 2) / 4);
			}
		}
	}
}

/*
 * (2026-12-22) The bit fields of Metal's four packed 16-bit formats, from the least significant bit: their widths, 0
 * after the last. Which channel each field is (the two readings in air_metal.c's rwa_pixel_format) does not matter
 * for averaging: both readings cut the word at the same places. NULL for any other format.
 */
static const uint8_t *
alioth_packed16_fields(NSUInteger format)
{
	static const uint8_t b5g6r5[] = { 5, 6, 5, 0 }, a1bgr5[] = { 1, 5, 5, 5, 0 }, abgr4[] = { 4, 4, 4, 4, 0 },
	    bgr5a1[] = { 5, 5, 5, 1, 0 };

	switch (format) {
	case MTLPixelFormatB5G6R5Unorm: return b5g6r5;
	case MTLPixelFormatA1BGR5Unorm: return a1bgr5;
	case MTLPixelFormatABGR4Unorm: return abgr4;
	case MTLPixelFormatBGR5A1Unorm: return bgr5a1;
	default: return NULL;
	}
}

/* the next level of a packed 16-bit format's mipmap chain: a 2x2 box of each bit field, rounded */
static void
alioth_half_texels16(const uint8_t *above, NSUInteger aw, NSUInteger ah, uint8_t *below, NSUInteger bw, NSUInteger bh,
    const uint8_t *fields)
{
	const uint16_t *a = (const uint16_t *)(const void *)above;
	uint16_t *b = (uint16_t *)(void *)below;

	for (NSUInteger y = 0; y < bh; y++) {
		for (NSUInteger x = 0; x < bw; x++) {
			NSUInteger x0 = MIN(2 * x, aw - 1), x1 = MIN(2 * x + 1, aw - 1);
			NSUInteger y0 = MIN(2 * y, ah - 1), y1 = MIN(2 * y + 1, ah - 1);
			uint16_t t[4] = { a[y0 * aw + x0], a[y0 * aw + x1], a[y1 * aw + x0], a[y1 * aw + x1] }, out = 0;
			unsigned shift = 0;

			for (const uint8_t *f = fields; *f != 0; shift += *f++) {
				unsigned mask = (1u << *f) - 1, sum = 0;

				for (int k = 0; k < 4; k++) {
					sum += (t[k] >> shift) & mask;
				}
				out |= (uint16_t)(((sum + 2) / 4) << shift);
			}
			b[y * bw + x] = out;
		}
	}
}

/*
 * (2026-12-23, metal_ds_blit=1: alioth_ds_blit_on says why) A copy between two depth/stencil textures by the processor,
 * each aspect the two share (air_metal.c rwa_texture_aspect_read, then _write). Only when the GPU's road --
 * rwa_texture_copy, freedreno's z/s blit of both planes -- was not taken: metal_gpu_t2t=0, or a texture not the
 * library's. 1 done, -1 failed and why.
 */
- (int)aliothDepthStencilCopy:(AliothMetalBlit *)b from:(struct rwa_texture *)t why:(char *)why size:(size_t)size
{
	NSUInteger format = [(id<MTLTexture>)b->source pixelFormat], to = [(id<MTLTexture>)b->destination pixelFormat];
	id other = b->destination;
	struct rwa_texture *d = [other respondsToSelector:@selector(mesaTexture)] ? [other mesaTexture] : NULL;
	unsigned both = alioth_ds_aspects(format) & alioth_ds_aspects(to);
	const unsigned so[3] = { (unsigned)b->sourceOrigin.x, (unsigned)b->sourceOrigin.y,
	    (unsigned)b->sourceOrigin.z };
	const unsigned dor[3] = { (unsigned)b->destinationOrigin.x, (unsigned)b->destinationOrigin.y,
	    (unsigned)b->destinationOrigin.z };
	const unsigned z[3] = { (unsigned)b->size.width, (unsigned)b->size.height,
	    (unsigned)MAX(b->size.depth, 1) };

	if (d == NULL || both == 0) {
		snprintf(why, size, "a texture-to-texture copy from pixel format %lu to %lu: no depth or stencil "
			 "aspect the two share", (unsigned long)format, (unsigned long)to);
		return -1;
	}
	for (unsigned aspect = 1; aspect <= 2; aspect++) {
		NSUInteger row = b->size.width * alioth_ds_aspect_bytes(format, aspect);
		void *staging;
		int rc;

		if (!(both & aspect)) {
			continue;
		}
		if ((staging = hm_malloc(12548, row * MAX(b->size.height, 1) * z[2])) == NULL) {
			snprintf(why, size, "no memory for a depth/stencil copy of %lux%lu",
				 (unsigned long)b->size.width, (unsigned long)b->size.height);
			return -1;
		}
		rc = mesa.texture_aspect_read(t, (unsigned)b->sourceLevel, (unsigned)b->sourceSlice, so, z,
		    aspect, staging, row, 0, why, size);
		if (rc == 0) {
			rc = mesa.texture_aspect_write(d, (unsigned)b->destinationLevel,
			    (unsigned)b->destinationSlice, dor, z, aspect, staging, row, 0, why, size);
		}
		hm_free(staging);
		if (rc != 0) {
			return -1;
		}
	}
	return 1;
}

/*
 * (2026-12-23, metal_ds_blit=1: alioth_ds_blit_on says why) A copy between a buffer and a depth or stencil texture, or
 * between two such textures, by the processor an aspect at a time (air_metal.c rwa_texture_aspect_read / _write; the
 * library maps the texture, and freedreno orders that against the GPU's work on it). The buffer's side is waited for
 * by the caller, as for any copy here. 1 done (or declined with a line, as Metal's validation would stop it), 0 not
 * such a copy, -1 failed and why.
 */
- (int)aliothDepthStencilBlit:(AliothMetalBlit *)b why:(char *)why size:(size_t)size
{
	BOOL in = b->kind == ALIOTH_BLIT_BUFFER_TO_TEXTURE;
	id texture = in ? b->destination : b->source;
	NSUInteger format = [(id<MTLTexture>)texture pixelFormat];
	unsigned has = alioth_ds_aspects(format), aspect = has;
	struct rwa_texture *t = [texture respondsToSelector:@selector(mesaTexture)] ? [texture mesaTexture] : NULL;

	if (has == 0) {
		return 0;
	}
	if (mesa.texture_aspect_read == NULL || mesa.texture_aspect_write == NULL) {
		snprintf(why, size, "a blit of a depth/stencil texture (pixel format %lu), and this compiler library "
			 "has no rwa_texture_aspect_read / _write", (unsigned long)format);
		return -1;
	}
	if (t == NULL) {
		snprintf(why, size, "a blit of a depth/stencil texture (pixel format %lu) that has no memory of the "
			 "library's", (unsigned long)format);
		return -1;
	}
	if (b->kind == ALIOTH_BLIT_TEXTURE_TO_TEXTURE) {
		return [self aliothDepthStencilCopy:b from:t why:why size:size];
	}
	/* which aspect: the format's one, or for Depth32Float_Stencil8 the option -- exactly one of the two, which
	 * Metal's validation insists on */
	if (has == 3) {
		aspect = (unsigned)(b->options & (MTLBlitOptionDepthFromDepthStencil |
		    MTLBlitOptionStencilFromDepthStencil));
		if (aspect != 1 && aspect != 2) {
			RW_ONCE("a blit between a buffer and a Depth32Float_Stencil8 texture with options 0x%lx: "
				"Metal takes exactly one of MTLBlitOptionDepthFromDepthStencil and "
				"...StencilFromDepthStencil for that format; not copied\n", (unsigned long)b->options);
			return 1;
		}
	}

	MTLOrigin at = in ? b->destinationOrigin : b->sourceOrigin;
	const unsigned origin[3] = { (unsigned)at.x, (unsigned)at.y, (unsigned)at.z };
	const unsigned z[3] = { (unsigned)b->size.width, (unsigned)b->size.height,
	    (unsigned)MAX(b->size.depth, 1) };
	int rc;

	if (in) {
		rc = mesa.texture_aspect_write(t, (unsigned)b->destinationLevel, (unsigned)b->destinationSlice,
		    origin, z, aspect, alioth_gpu_bytes(b->source) + b->sourceOffset, b->sourceBytesPerRow,
		    b->sourceBytesPerImage, why, size);
	} else {
		rc = mesa.texture_aspect_read(t, (unsigned)b->sourceLevel, (unsigned)b->sourceSlice, origin, z,
		    aspect, alioth_gpu_bytes(b->destination) + b->destinationOffset, b->destinationBytesPerRow,
		    b->destinationBytesPerImage, why, size);
	}
	return rc == 0 ? 1 : -1;
}

/* One blit record, by the processor (see AliothMetalBlit). NO and the reason when it cannot be done. */
- (BOOL)runBlit:(AliothMetalBlit *)b why:(char *)why size:(size_t)size
{
	struct rwa_device *device = [[_queue device] mesaDevice];

	/*
	 * (the K40's) A buffer copy or fill between buffers of the library's: done by the GPU in the work's own order
	 * (rwa_buffer_copy, rwa_buffer_fill), so nothing waits for what came before it. VectorKit's command buffers
	 * carry six or seven blits each and every one of them waited (metal_stats=1: 1242 in 2.1 s, logs/101521).
	 */
	if (b->kind == ALIOTH_BLIT_BUFFER_TO_BUFFER && mesa.buffer_copy != NULL) {
		struct rwa_buffer *src = [b->source respondsToSelector:@selector(mesaBuffer)] ? [b->source mesaBuffer] : NULL;
		struct rwa_buffer *dst = [b->destination respondsToSelector:@selector(mesaBuffer)] ?
		    [b->destination mesaBuffer] : NULL;

		if (src != NULL && dst != NULL) {
			alioth_stat(ST_BLIT_GPU, alioth_stat_now());
			if (mesa.buffer_copy(dst, b->destinationOffset, src, b->sourceOffset, b->length, why, size) != 0) {
				[self failWith:why];
				return NO;
			}
			return YES;
		}
	}
	if (b->kind == ALIOTH_BLIT_FILL && mesa.buffer_fill != NULL) {
		struct rwa_buffer *dst = [b->destination respondsToSelector:@selector(mesaBuffer)] ?
		    [b->destination mesaBuffer] : NULL;

		if (dst != NULL) {
			alioth_stat(ST_BLIT_GPU, alioth_stat_now());
			if (mesa.buffer_fill(dst, b->destinationOffset, b->length, (unsigned char)b->value, why, size) != 0) {
				[self failWith:why];
				return NO;
			}
			return YES;
		}
	}
	/*
	 * (the K40's) A multisample resolve is the GPU's too (rwa_texture_resolve: pipe->blit, which freedreno orders after
	 * the pass's draws by its resource tracking, and a flush without a wait), so nothing waits for it either: it waited
	 * here with everything else, once a frame for a renderer that resolves (VectorKit: 312 blits by the processor in
	 * 2 s with buffer copies and fills already off this road, logs/103919).
	 */
	if (b->kind == ALIOTH_BLIT_RESOLVE) {
		if (mesa.texture_resolve == NULL) {
			snprintf(why, size, "a multisample resolve, and this compiler library has no rwa_texture_resolve");
			[self failWith:why];
			return NO;
		}
		alioth_stat(ST_BLIT_GPU, alioth_stat_now());
		if (mesa.texture_resolve(device, [b->source mesaTexture], [b->destination mesaTexture], why, size) != 0) {
			[self failWith:why];
			return NO;
		}
		return YES;
	}
	/*
	 * (the K40's) A texture-to-texture copy between the library's textures: the GPU's too (rwa_texture_copy, the 2D
	 * engine in the work's order). VectorKit makes about five a frame (1083 in 2 s, logs/105822), each read out and
	 * written back by the processor after a finish.
	 */
	/*
	 * (On unless boot-arg metal_gpu_t2t=0. It was off for an afternoon on suspicion: GL work in the same process
	 * crashed with pc 0 after VectorKit had been copying textures this way. The crash was the GL library's -- a
	 * context freed on one thread while current on another, its address reused (hk f7b94ce, "a freed context was
	 * this thread's current one ... forgotten" in the rounds after) -- and the copy was clean with the fix.)
	 */
	static int gpu_t2t = -1;

	if (gpu_t2t < 0) {
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		gpu_t2t = !(sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "metal_gpu_t2t=0") != NULL);
	}
	if (b->kind == ALIOTH_BLIT_TEXTURE_TO_TEXTURE && mesa.texture_copy != NULL && gpu_t2t) {
		struct rwa_texture *src = [b->source mesaTexture], *dst = [b->destination mesaTexture];

		if (src != NULL && dst != NULL) {
			const unsigned so[3] = { (unsigned)b->sourceOrigin.x, (unsigned)b->sourceOrigin.y,
			    (unsigned)b->sourceOrigin.z };
			const unsigned dor[3] = { (unsigned)b->destinationOrigin.x, (unsigned)b->destinationOrigin.y,
			    (unsigned)b->destinationOrigin.z };
			const unsigned z[3] = { (unsigned)b->size.width, (unsigned)b->size.height,
			    (unsigned)MAX(b->size.depth, 1) };

			alioth_stat(ST_BLIT_GPU, alioth_stat_now());
			if (mesa.texture_copy(dst, (unsigned)b->destinationLevel, (unsigned)b->destinationSlice, dor, src,
			    (unsigned)b->sourceLevel, (unsigned)b->sourceSlice, so, z, why, size) != 0) {
				[self failWith:why];
				return NO;
			}
			return YES;
		}
	}
	/*
	 * (the K40's) Mipmaps by the GPU too (rwa_texture_mipmaps: a linear blit a level, every slice and face, in the
	 * work's order): no finish first, and every colour format the GPU renders -- the processor's road below makes
	 * slice 0 of 8-bit formats only, after waiting for everything. If the library declines, that road.
	 */
	if (b->kind == ALIOTH_BLIT_MIPMAPS && mesa.texture_mipmaps != NULL && [b->destination mesaTexture] != NULL) {
		alioth_stat(ST_BLIT_GPU, alioth_stat_now());
		if (mesa.texture_mipmaps([b->destination mesaTexture], why, size) == 0) {
			return YES;
		}
		RW_AGAIN("mipmaps by the GPU: %s; by the processor instead\n", why);
		why[0] = 0;
	}
	alioth_stat(ST_BLIT, alioth_stat_now());
	if (alioth_stats_on && b->kind < 8) {
		__atomic_fetch_add(&alioth_blit_kinds[b->kind], 1, __ATOMIC_RELAXED);
	}
	/*
	 * (the K40's) Between a buffer and a texture the processor copies, and waits only for the buffer's own GPU work
	 * (rwa_buffer_wait: its writes before reading it, everything on it before writing it); the texture side is
	 * waited for by the library's own write and read of it (texture_subdata, a READ transfer), which freedreno
	 * synchronises per resource. VectorKit uploads into textures about once a frame (284 in 2 s).
	 */
	BOOL waited = NO;

	if ((b->kind == ALIOTH_BLIT_BUFFER_TO_TEXTURE || b->kind == ALIOTH_BLIT_TEXTURE_TO_BUFFER) &&
	    mesa.buffer_wait != NULL) {
		id buffer = b->kind == ALIOTH_BLIT_BUFFER_TO_TEXTURE ? b->source : b->destination;
		struct rwa_buffer *mb = [buffer respondsToSelector:@selector(mesaBuffer)] ? [buffer mesaBuffer] : NULL;

		if (mb != NULL) {
			if (mesa.buffer_wait(mb, b->kind == ALIOTH_BLIT_TEXTURE_TO_BUFFER, why, size) != 0) {
				[self failWith:why];
				return NO;
			}
			waited = YES;
		}
	}
	/* what came before it in this buffer, finished: the processor reads and writes here */
	if (!waited && device != NULL && alioth_finish(device, why, size) != 0) {
		[self failWith:why];
		return NO;
	}
	/* (12-09, metal_nocopy=1: a no-copy buffer's bytes here are its GPU copy -- alioth_gpu_bytes -- as the GPU's own
	 * work in this buffer sees them; the caller's pages get them back after it, AliothMirror) */
	/* (2026-12-23) metal_ds_blit=1: a depth or stencil texture's side an aspect at a time (alioth_ds_blit_on) */
	if (alioth_ds_blit_on() && (b->kind == ALIOTH_BLIT_BUFFER_TO_TEXTURE ||
	    b->kind == ALIOTH_BLIT_TEXTURE_TO_BUFFER || b->kind == ALIOTH_BLIT_TEXTURE_TO_TEXTURE)) {
		int ds = [self aliothDepthStencilBlit:b why:why size:size];

		if (ds < 0) {
			[self failWith:why];
			return NO;
		}
		if (ds > 0) {
			return YES;
		}
	}
	switch (b->kind) {
	case ALIOTH_BLIT_FILL:
		memset(alioth_gpu_bytes(b->destination) + b->destinationOffset, b->value, b->length);
		return YES;
	case ALIOTH_BLIT_BUFFER_TO_BUFFER:
		memmove(alioth_gpu_bytes(b->destination) + b->destinationOffset,
			alioth_gpu_bytes(b->source) + b->sourceOffset, b->length);
		return YES;
	case ALIOTH_BLIT_BUFFER_TO_TEXTURE:
		alioth_texture_in(b->destination, alioth_gpu_bytes(b->source) + b->sourceOffset,
				  b->sourceBytesPerRow, b->sourceBytesPerImage, b->destinationOrigin, b->size,
				  b->destinationLevel, b->destinationSlice);
		return YES;
	case ALIOTH_BLIT_TEXTURE_TO_BUFFER:
		alioth_texture_out(b->source, alioth_gpu_bytes(b->destination) + b->destinationOffset,
				   b->destinationBytesPerRow, b->destinationBytesPerImage, b->sourceOrigin, b->size,
				   b->sourceLevel, b->sourceSlice);
		return YES;
	case ALIOTH_BLIT_TEXTURE_TO_TEXTURE: {
		NSUInteger bpp = alioth_texel_bytes([(id<MTLTexture>)b->source pixelFormat]);
		NSUInteger stride = b->size.width * bpp, image = stride * b->size.height;
		void *staging;

		if (bpp == 0) {
			snprintf(why, size, "a texture-to-texture copy of pixel format %lu, whose texels this driver "
				 "does not know the size of", (unsigned long)[(id<MTLTexture>)b->source pixelFormat]);
			[self failWith:why];
			return NO;
		}
		if ((staging = hm_malloc(12811, image * MAX(b->size.depth, 1))) == NULL) {
			snprintf(why, size, "no memory for a texture copy of %lu bytes",
				 (unsigned long)(image * MAX(b->size.depth, 1)));
			[self failWith:why];
			return NO;
		}
		alioth_texture_out(b->source, staging, stride, image, b->sourceOrigin, b->size, b->sourceLevel,
				   b->sourceSlice);
		alioth_texture_in(b->destination, staging, stride, image, b->destinationOrigin, b->size,
				  b->destinationLevel, b->destinationSlice);
		hm_free(staging);
		return YES;
	}
	case ALIOTH_BLIT_MIPMAPS: {
		id<MTLTexture> texture = b->destination;
		NSUInteger bpp = alioth_texel_bytes([texture pixelFormat]), w = [texture width], h = [texture height];
		NSUInteger levels = [texture mipmapLevelCount], format = [texture pixelFormat];
		const uint8_t *fields = alioth_packed16_fields(format);
		uint8_t *above, *below;

		/* (a box of bytes is right for 8-bit channels only; sRGB is averaged as stored, a small error.
		 * The packed 16-bit four by their bit fields since 2026-12-22: 41-43 were averaged as bytes,
		 * wrong, and 40 refused) */
		if (bpp == 0 || format == MTLPixelFormatRGBA16Float || format == MTLPixelFormatR16Float ||
		    format == MTLPixelFormatRG16Float || format == MTLPixelFormatR32Float || format == MTLPixelFormatRGBA32Float ||
		    format == MTLPixelFormatRG32Float || format == MTLPixelFormatDepth32Float) {
			RW_ONCE("mipmaps of pixel format %lu are not made: this driver averages 8-bit channels and "
				"the packed 16-bit formats only\n", (unsigned long)format);
			return YES;
		}
		if ((above = hm_malloc(12841, w * h * bpp)) == NULL) {
			snprintf(why, size, "no memory for a mipmap chain");
			[self failWith:why];
			return NO;
		}
		alioth_texture_out(texture, above, w * bpp, w * h * bpp, MTLOriginMake(0, 0, 0), MTLSizeMake(w, h, 1), 0, 0);
		for (NSUInteger level = 1; level < levels && (w > 1 || h > 1); level++) {
			NSUInteger bw = MAX(w / 2, 1), bh = MAX(h / 2, 1);

			if ((below = hm_malloc(12850, bw * bh * bpp)) == NULL) {
				break;
			}
			if (fields != NULL) {
				alioth_half_texels16(above, w, h, below, bw, bh, fields);
			} else {
				alioth_half_texels(above, w, h, below, bw, bh, bpp);
			}
			alioth_texture_in(texture, below, bw * bpp, bw * bh * bpp, MTLOriginMake(0, 0, 0),
					  MTLSizeMake(bw, bh, 1), level, 0);
			hm_free(above);
			above = below;
			w = bw;
			h = bh;
		}
		hm_free(above);
		return YES;
	}
	}
	return YES;
}

/* (the K40's) a place in the queue's order, taken now (-[AliothMetalCommandQueue aliothCommitInOrder:]) */
- (void)enqueue
{
	[_queue aliothEnqueue:self];
}

/* (the K40's) run when every buffer enqueued before it has run -- now, or by the thread that runs those */
- (void)commit
{
	HM_SCOPE(HM_COMMIT);
	if (_committed) {
		return;         /* (committed twice: Metal's validation would stop the application; once is what ran) */
	}
	_committed = YES;
	_status = RW_CB_COMMITTED;
	if (alioth_ca_metal_armed) {
		uint64_t n = __atomic_add_fetch(&alioth_ca_metal_buffers, 1, __ATOMIC_RELAXED);    /* (12-06: ca_metal=1's count) */

		if (alioth_ca_metal_drill == CA_DRILL_CRASH && n == CA_METAL_DRILL_BUFFER) {
			/* (2026-12-12, S2.0 b) the drill: a crash of the compositor on Metal, a strike */
			rw_print("ca_metal_drill=crash: command buffer %d of the compositor on Metal: backboardd is ended (abort) "
			         "on purpose; the strike stays (" CA_METAL_STRIKES ")\n", CA_METAL_DRILL_BUFFER);
			abort();
		}
	}
	if (__atomic_load_n(&alioth_ycbcr_live, __ATOMIC_RELAXED) != 0) {
		[self aliothYCbCrRefresh];      /* (12-07, R-9 G3: on the committing thread, before the buffer is run) */
	}
	/* (2026-12-23, metal_draw_trace=N) the trace's clock, its trigger file, a frame's start or end
	 * (alioth_trace_commit) */
	if (__builtin_expect(alioth_trace_mode != TRACE_OFF, 0)) {
		alioth_trace_commit(self);
	}
	[_queue aliothCommitInOrder:self];
}

/*
 * (2026-12-07, R-9 G3) Every MTLPixelFormatYCBCR8_420_2P copy this buffer's draws, dispatches or blits read, converted
 * again from its IOSurface if the surface has changed since (-[AliothMetalTexture aliothYCbCrUpdate]): CoreAnimation does
 * not make the texture again for a new frame in the same surface. Looked for only while such copies are alive.
 */
- (void)aliothYCbCrRefresh
{
	Class texture_class = [AliothMetalTexture class];

	for (id item in _work) {
		id *lists[2] = { NULL, NULL };
		unsigned counts[2] = { 0, 0 };

		if ([item isKindOfClass:[AliothMetalWork class]]) {
			AliothMetalWork *w = item;

			lists[0] = w->textures;
			counts[0] = MIN(w->textureCount, (unsigned)RW_MAX_BUFFERS);
			lists[1] = w->vertexTextures;
			counts[1] = MIN(w->vertexTextureCount, (unsigned)RW_MAX_BUFFERS);
		} else if ([item isKindOfClass:[AliothMetalBlit class]]) {
			lists[0] = &((AliothMetalBlit *)item)->source;
			counts[0] = 1;
		}
		for (unsigned l = 0; l < 2; l++) {
			for (unsigned i = 0; i < counts[l]; i++) {
				id t = lists[l][i];

				if (t != nil && [t isKindOfClass:texture_class]) {
					(void)[(AliothMetalTexture *)t aliothYCbCrUpdate];
				}
			}
		}
	}
}

/* (12-10, W10 P4.2) _mirrorState's bits: a texture's copy has a work's writes its buffer's copy was not given (DIRTY), a
 * texture's copy lacks what its buffer's copy was given since it was filled (STALE), the buffer's copy was given a
 * texture's writes (GIVEN: it is copied back); the work being stepped names it (NAMED) and may write it (WRITTEN) */
enum { ALIOTH_MS_DIRTY = 1, ALIOTH_MS_STALE = 2, ALIOTH_MS_GIVEN = 4, ALIOTH_MS_NAMED = 8, ALIOTH_MS_WRITTEN = 16 };

/* (12-09, W9 A3.2: metal_nocopy=1) one thing a work names, noted if it is a mirror (a no-copy buffer, a texture over
 * caller memory, or a view of one: its root), once, with whether the work may write it. (12-10, W10 P4.2) While
 * stepping through a run: the entry marked for -aliothMirrorStep: instead. (12-10, W10 P4.3) `taken`: found in an
 * argument buffer's set, which retains nothing -- taken with -_tryRetain, passed over if it is going already. */
- (void)aliothMirrorNote:(id)object written:(BOOL)written
{
	[self aliothMirrorNote:object written:written taken:NO];
}

- (void)aliothMirrorNote:(id)object written:(BOOL)written taken:(BOOL)taken
{
	id m = nil;

	if (object == nil) {
		return;
	}
	if ([object isKindOfClass:[AliothMetalBuffer class]]) {
		m = [(AliothMetalBuffer *)object aliothIsMirror] ? object : nil;
	} else if ([object isKindOfClass:[AliothMetalTexture class]]) {
		m = [(AliothMetalTexture *)object aliothMirrorRoot];
	}
	if (m == nil) {
		return;
	}
	for (unsigned i = 0; i < _mirrorCount; i++) {
		if (_mirrorUses[i] == m) {
			if (_mirrorStepping) {
				_mirrorState[i] |= ALIOTH_MS_NAMED | (written ? ALIOTH_MS_WRITTEN : 0);
				return;
			}
			_mirrorWrites[i] |= written;
			return;
		}
	}
	if (_mirrorStepping) {
		return;         /* (not among the ones its run began with: nothing to keep in step) */
	}
	if (_mirrorCount == _mirrorRoom) {
		unsigned room = _mirrorRoom != 0 ? _mirrorRoom * 2 : 8;
		id *uses = hm_realloc(12987, _mirrorUses, room * sizeof(id));
		BOOL *writes = uses != NULL ? hm_realloc(12988, _mirrorWrites, room * sizeof(BOOL)) : NULL;

		if (uses != NULL) {
			_mirrorUses = uses;
		}
		if (writes == NULL) {
			RW_AGAIN("metal_nocopy: no memory to note a command buffer's mirrors; one is not kept in step\n");
			return;
		}
		_mirrorWrites = writes;
		_mirrorRoom = room;
	}
	if (!taken) {
		[m retain];
	} else if (!alioth_try_retain(m)) {
		return;
	}
	_mirrorUses[_mirrorCount] = m;
	_mirrorWrites[_mirrorCount++] = written;
}

/* (12-10, W10 P4.3) the mirrors an MTLArgumentEncoder encoded into `buffer`, if it is an argument buffer of ours:
 * noted as read (what says written is -useResource:'s MTLResourceUsageWrite). Under alioth_mirror_lock; not while
 * stepping through a run. */
- (void)aliothMirrorHeldBy:(id)buffer
{
	CFSetRef set;

	if (_mirrorStepping || buffer == nil || __atomic_load_n(&alioth_arg_holders_n, __ATOMIC_RELAXED) == 0 ||
	    alioth_arg_holders == NULL || (set = CFDictionaryGetValue(alioth_arg_holders, (const void *)buffer)) == NULL) {
		return;
	}
	CFIndex n = CFSetGetCount(set);
	const void *small[16], **all = n <= 16 ? small : hm_malloc(13021, (size_t)n * sizeof(void *));

	if (n == 0 || all == NULL) {
		return;
	}
	CFSetGetValues(set, all);
	for (CFIndex i = 0; i < n; i++) {
		[self aliothMirrorNote:(id)all[i] written:NO taken:YES];
	}
	if (all != small) {
		hm_free(all);
	}
}

/* (12-10, W10 P4.3) -useResource:usage: and its kin, from any encoder of this buffer before it is committed (a parallel
 * encoder's on several threads: under alioth_mirror_lock): the resource's mirror noted for its whole run, written when
 * the usage has MTLResourceUsageWrite. Nothing while no mirror lives (without metal_nocopy=1, never). */
- (void)aliothMirrorUse:(id)resource usage:(NSUInteger)usage
{
	if (resource == nil || __atomic_load_n(&alioth_mirrors, __ATOMIC_RELAXED) == 0) {
		return;
	}
	pthread_mutex_lock(&alioth_mirror_lock);
	[self aliothMirrorNote:resource written:(usage & 2) != 0];     /* (MTLResourceUsageWrite) */
	pthread_mutex_unlock(&alioth_mirror_lock);
}

/* (12-09, W9 A3.2; 12-10: one item, for -aliothMirrorsIn and -aliothMirrorStep:) what a work or a blit names: each
 * bound object written where its pipeline stage stores to that slot (its reflection), as a render pass's attachment or
 * a blit's destination; read anywhere else -- and (W10 P4.3) the mirrors encoded into the buffers it binds */
- (void)aliothMirrorNoteItem:(id)item
{
	if (object_getClass(item) == [AliothMetalWork class]) {
		AliothMetalWork *w = item;

		if (w->pipeline != nil) {
			uint64_t wb = [w->pipeline aliothWrittenSlots:0 textures:NO];
			uint64_t wt = [w->pipeline aliothWrittenSlots:0 textures:YES];

			for (unsigned i = 0; i < w->count && i < RW_MAX_BUFFERS; i++) {
				[self aliothMirrorNote:w->buffers[i] written:(wb >> i) & 1];
				[self aliothMirrorHeldBy:w->buffers[i]];
			}
			for (unsigned i = 0; i < w->textureCount && i < RW_MAX_BUFFERS; i++) {
				[self aliothMirrorNote:w->textures[i] written:(wt >> i) & 1];
			}
			[self aliothMirrorNote:w->indirectBuffer written:NO];
			return;
		}
		if (w->render != nil) {
			uint64_t vb = [w->render aliothWrittenSlots:0 textures:NO], fb = [w->render aliothWrittenSlots:1 textures:NO];
			uint64_t vt = [w->render aliothWrittenSlots:0 textures:YES], ft = [w->render aliothWrittenSlots:1 textures:YES];

			for (unsigned i = 0; i < w->vertexBufferCount && i < RW_MAX_BUFFERS; i++) {
				[self aliothMirrorNote:w->vertexBuffers[i] written:(vb >> i) & 1];
				[self aliothMirrorHeldBy:w->vertexBuffers[i]];
			}
			for (unsigned i = 0; i < w->count && i < RW_MAX_BUFFERS; i++) {
				[self aliothMirrorNote:w->buffers[i] written:(fb >> i) & 1];
				[self aliothMirrorHeldBy:w->buffers[i]];
			}
			for (unsigned i = 0; i < w->vertexTextureCount && i < RW_MAX_BUFFERS; i++) {
				[self aliothMirrorNote:w->vertexTextures[i] written:(vt >> i) & 1];
			}
			for (unsigned i = 0; i < w->textureCount && i < RW_MAX_BUFFERS; i++) {
				[self aliothMirrorNote:w->textures[i] written:(ft >> i) & 1];
			}
			[self aliothMirrorNote:w->indexBuffer written:NO];
			[self aliothMirrorNote:w->indirectBuffer written:NO];
		}
		/* (a pass's attachments, a clear-only pass's too) */
		for (unsigned i = 0; i < w->colorCount && i < 8; i++) {
			[self aliothMirrorNote:w->color[i] written:YES];
		}
		[self aliothMirrorNote:w->depth written:YES];
	} else if ([item isKindOfClass:[AliothMetalBlit class]]) {
		[self aliothMirrorNote:((AliothMetalBlit *)item)->source written:NO];
		[self aliothMirrorNote:((AliothMetalBlit *)item)->destination written:YES];
	}
}

/*
 * (12-10, W10 P4.2; under alioth_mirror_lock, once every mirror is noted) A no-copy buffer and a texture over it, or
 * two textures over one buffer, among them: the buffer noted too (read) where only its textures are named -- its GPU
 * copy is what the others are kept in step through -- and each one's family set for -aliothMirrorStep:.
 */
- (void)aliothMirrorFamilies
{
	Class bc = [AliothMetalBuffer class];
	const unsigned n = _mirrorCount;
	BOOL any = NO;

	for (unsigned i = 0; i < n; i++) {
		id b = [_mirrorUses[i] isKindOfClass:bc] ? nil : [_mirrorUses[i] aliothMirrorBuffer];
		BOOL shared = NO;

		for (unsigned j = 0; b != nil && j < n && !shared; j++) {
			shared = j != i && (_mirrorUses[j] == b || (![_mirrorUses[j] isKindOfClass:bc] &&
			    [_mirrorUses[j] aliothMirrorBuffer] == b));
		}
		if (shared) {
			[self aliothMirrorNote:b written:NO];   /* (nothing when it is there already) */
			any = YES;
		}
	}
	if (!any) {
		return;
	}
	hm_free(_mirrorFamily);
	hm_free(_mirrorState);
	_mirrorFamily = hm_malloc(13131, _mirrorCount * sizeof(int));
	_mirrorState = hm_calloc(13132, _mirrorCount, 1);
	if (_mirrorFamily == NULL || _mirrorState == NULL) {
		RW_AGAIN("metal_nocopy: no memory to keep a no-copy buffer and the textures over it in step in one command "
			 "buffer; each keeps its own copy until it is done\n");
		return;
	}
	for (unsigned i = 0; i < _mirrorCount; i++) {
		_mirrorFamily[i] = -1;
	}
	for (unsigned i = 0; i < _mirrorCount; i++) {
		id b = [_mirrorUses[i] isKindOfClass:bc] ? nil : [_mirrorUses[i] aliothMirrorBuffer];

		for (unsigned j = 0; b != nil && j < _mirrorCount; j++) {
			if (_mirrorUses[j] == b) {
				_mirrorFamily[i] = (int)j;
				_mirrorFamily[j] = (int)j;
				break;
			}
		}
	}
	_mirrorSync = YES;
}

/*
 * (12-10, W10 P4.2) Before each work or blit of a run with families (-aliothMirrorFamilies): for each family the item
 * names -- a no-copy buffer at f and the textures over it --
 *   - when it names a member other than a texture whose copy has another work's writes (DIRTY), or names a texture
 *     whose copy lacks what the buffer's was given (STALE): every DIRTY texture's texels into the buffer's copy (which is
 *     then GIVEN, and every other texture STALE), then each STALE texture it names filled from the buffer's copy;
 *   - then what it may write: the buffer -> every texture STALE; a texture -> DIRTY.
 * A texture written by one work and read by the next through itself costs nothing; through the buffer, one copy.
 */
- (void)aliothMirrorStep:(id)item
{
	BOOL locked = NO;

	_mirrorStepping = YES;
	[self aliothMirrorNoteItem:item];
	_mirrorStepping = NO;
	for (unsigned f = 0; f < _mirrorCount; f++) {
		unsigned named = 0;
		BOOL need = NO;

		if (_mirrorFamily[f] != (int)f) {
			continue;
		}
		for (unsigned i = 0; i < _mirrorCount; i++) {
			if (_mirrorFamily[i] == (int)f && (_mirrorState[i] & ALIOTH_MS_NAMED) != 0) {
				named++;
				need |= (_mirrorState[i] & ALIOTH_MS_STALE) != 0;
			}
		}
		if (named == 0) {
			continue;
		}
		for (unsigned i = 0; i < _mirrorCount && !need; i++) {
			need = i != f && _mirrorFamily[i] == (int)f && (_mirrorState[i] & ALIOTH_MS_DIRTY) != 0 &&
			    named > ((_mirrorState[i] & ALIOTH_MS_NAMED) != 0 ? 1u : 0u);
		}
		if (need) {
			if (!locked) {
				pthread_mutex_lock(&alioth_mirror_lock);
				locked = YES;
			}
			RW_AGAIN("metal_nocopy: a no-copy buffer and a texture over it used in one command buffer: their GPU copies "
				 "kept in step between its works\n");
			for (unsigned i = 0; i < _mirrorCount; i++) {
				if (i == f || _mirrorFamily[i] != (int)f || (_mirrorState[i] & ALIOTH_MS_DIRTY) == 0) {
					continue;
				}
				[(AliothMetalTexture *)_mirrorUses[i] aliothMirrorSync:YES];
				_mirrorState[i] &= (unsigned char)~ALIOTH_MS_DIRTY;
				_mirrorState[f] |= ALIOTH_MS_GIVEN;
				for (unsigned k = 0; k < _mirrorCount; k++) {
					if (k != f && k != i && _mirrorFamily[k] == (int)f) {
						_mirrorState[k] |= ALIOTH_MS_STALE;
					}
				}
			}
			for (unsigned i = 0; i < _mirrorCount; i++) {
				if (i != f && _mirrorFamily[i] == (int)f &&
				    (_mirrorState[i] & (ALIOTH_MS_NAMED | ALIOTH_MS_STALE)) == (ALIOTH_MS_NAMED | ALIOTH_MS_STALE)) {
					[(AliothMetalTexture *)_mirrorUses[i] aliothMirrorSync:NO];
					_mirrorState[i] &= (unsigned char)~ALIOTH_MS_STALE;
				}
			}
		}
		for (unsigned i = 0; i < _mirrorCount; i++) {
			if (_mirrorFamily[i] != (int)f) {
				continue;
			}
			if (i == f && (_mirrorState[i] & ALIOTH_MS_WRITTEN) != 0) {
				for (unsigned k = 0; k < _mirrorCount; k++) {
					if (k != f && _mirrorFamily[k] == (int)f) {
						_mirrorState[k] |= ALIOTH_MS_STALE;
					}
				}
			} else if (i != f && (_mirrorState[i] & ALIOTH_MS_WRITTEN) != 0) {
				_mirrorState[i] |= ALIOTH_MS_DIRTY;
			}
		}
		for (unsigned i = 0; i < _mirrorCount; i++) {
			if (_mirrorFamily[i] == (int)f) {
				_mirrorState[i] &= (unsigned char)~(ALIOTH_MS_NAMED | ALIOTH_MS_WRITTEN);
			}
		}
	}
	if (locked) {
		pthread_mutex_unlock(&alioth_mirror_lock);
	}
}

/*
 * (12-10, W10 P4.2) After the run's last work: of each family, what is copied back once the GPU is done is what holds
 * the last writes -- the buffer when it was written or GIVEN a texture's writes, and after it a texture still DIRTY --
 * and not a texture whose writes the buffer's copy holds (its copy may be older than the buffer's there). Serials as
 * -aliothMirrorsIn would have set them for that.
 */
- (void)aliothMirrorSyncEnd
{
	pthread_mutex_lock(&alioth_mirror_lock);
	for (unsigned i = 0; i < _mirrorCount; i++) {
		uint64_t *s;

		if (_mirrorFamily[i] < 0) {
			continue;
		}
		s = [_mirrorUses[i] aliothMirrorSerials];
		if (_mirrorFamily[i] == (int)i) {
			if ((_mirrorState[i] & ALIOTH_MS_GIVEN) != 0 && !_mirrorWrites[i]) {
				_mirrorWrites[i] = YES;
				s[0] = _mirrorRun;
			}
		} else if (_mirrorWrites[i] && (_mirrorState[i] & ALIOTH_MS_DIRTY) == 0) {
			_mirrorWrites[i] = NO;
			if (s[0] == _mirrorRun) {
				s[0] = s[1];
			}
		}
	}
	pthread_mutex_unlock(&alioth_mirror_lock);
}

/*
 * (12-09, W9 A3.2: metal_nocopy=1) Before this buffer's work runs (AliothMirror): every mirror its draws, dispatches and
 * blits name -- written where its pipeline stage stores to that slot (its reflection), as a render pass's attachment or a
 * blit's destination; read anywhere else -- the earlier GPU writes of the same pages copied back first, then each
 * filled from the caller's memory; the ones it may write are this run's to copy back (-aliothMirrorsBack:).
 */
- (void)aliothMirrorsIn
{
	/* (12-10, W10 P4.3: under the lock from the start -- the argument buffers' sets are read under it) */
	pthread_mutex_lock(&alioth_mirror_lock);
	for (id item in _work) {
		[self aliothMirrorNoteItem:item];
	}
	if (_mirrorCount == 0) {
		pthread_mutex_unlock(&alioth_mirror_lock);
		return;
	}
	[self aliothMirrorFamilies];         /* (12-10, W10 P4.2) */
	_mirrorRun = ++alioth_mirror_serial;
	for (unsigned i = 0; i < _mirrorCount; i++) {
		alioth_mirror_settle(_mirrorUses[i]);
	}
	/* (buffers before the textures over them: where both cover the same bytes, the texture's are filled last) */
	for (unsigned pass = 0; pass < 2; pass++) {
		for (unsigned i = 0; i < _mirrorCount; i++) {
			if ([_mirrorUses[i] isKindOfClass:[AliothMetalBuffer class]] == (pass == 0)) {
				[_mirrorUses[i] aliothMirrorUpload];
			}
		}
	}
	for (unsigned i = 0; i < _mirrorCount; i++) {
		if (_mirrorWrites[i]) {
			[_mirrorUses[i] aliothMirrorSerials][0] = _mirrorRun;
		}
	}
	pthread_mutex_unlock(&alioth_mirror_lock);
}

/*
 * (12-09, W9 A3.2: metal_nocopy=1) Once the GPU has finished this buffer, before its status, waiters and completed
 * handlers hear of it: every mirror it may have written copied back into the caller's memory (buffers first, then the
 * textures over them) -- unless a later buffer's run did it already. `ok` NO (the buffer failed): let go of uncopied.
 */
- (void)aliothMirrorsBack:(BOOL)ok
{
	if (_mirrorCount == 0 || _mirrorRun == 0) {
		return;
	}
	pthread_mutex_lock(&alioth_mirror_lock);
	for (unsigned pass = 0; pass < 2; pass++) {
		for (unsigned i = 0; i < _mirrorCount; i++) {
			uint64_t *s = [_mirrorUses[i] aliothMirrorSerials];

			if (!_mirrorWrites[i] || [_mirrorUses[i] isKindOfClass:[AliothMetalBuffer class]] != (pass == 0) ||
			    s[1] >= _mirrorRun) {
				continue;
			}
			if (ok) {
				[_mirrorUses[i] aliothMirrorCopyBack:NO];
			}
			s[1] = _mirrorRun;
		}
	}
	pthread_mutex_unlock(&alioth_mirror_lock);
}

/* (the K40's, 11-16) boot-arg metal_strict=1: a refused piece of work fails its whole command buffer (the old way) */
static BOOL
alioth_strict(void)
{
	static dispatch_once_t once;
	static BOOL strict;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		strict = sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "metal_strict=1") != NULL;
		if (strict) {
			rw_print("metal_strict=1: a refused draw, dispatch or blit fails its whole command buffer\n");
		}
	});
	return strict;
}

/*
 * (the K40's, 11-16) A pass's load actions without a draw: the clear-only pass, and a refused draw that carried them.
 * Colour attachments are cleared in groups of the same colour -- rwa_render_clear takes one colour, and an attachment
 * left NULL in its list is kept -- the depth/stencil with the first group.
 */
- (BOOL)aliothClearPass:(AliothMetalWork *)work why:(char *)why size:(size_t)size
{
	struct rwa_texture *color[8] = { NULL };
	struct rwa_device *device = [[_queue device] mesaDevice];

	for (unsigned i = 0; i < work->colorCount && i < 8; i++) {
		color[i] = [work->color[i] mesaTexture];
	}
	if (device == NULL || mesa.render_clear == NULL) {
		snprintf(why, size, "clear-only pass has no GPU or compiler library clear entry point");
		return NO;
	}
	unsigned left = work->clearMask;
	BOOL first = YES;

	if (left == 0 && work->clears) {
		left = (1u << work->colorCount) - 1;     /* (recorded without the mask: every attachment, one colour) */
		for (unsigned i = 0; i < work->colorCount && i < 8; i++) {
			memcpy(work->clearColors[i], work->clearColor, sizeof(work->clearColor));
		}
	}
	do {
		struct rwa_texture *group[8] = { NULL };
		const float *colour = NULL;

		if (left != 0) {
			unsigned lead = (unsigned)__builtin_ctz(left);

			colour = work->clearColors[lead];
			for (unsigned i = lead; i < work->colorCount && i < 8; i++) {
				if ((left & (1u << i)) && memcmp(work->clearColors[i], colour, sizeof(work->clearColors[i])) == 0) {
					group[i] = color[i];
					left &= ~(1u << i);
				}
			}
		}
		BOOL zs = first && (work->clearsDepth || work->clearsStencil);

		if (colour != NULL || zs) {
			struct rwa_texture *depth = NULL;

			if (zs) {
				depth = work->splitZS != nil ? [work->splitZS prepare:why size:size] : [work->depth mesaTexture];
				if (work->splitZS != nil && depth == NULL) {
					return NO;
				}
			}
			if (mesa.render_clear(device, group, work->colorCount, colour, depth,
			    zs && work->clearsDepth ? &work->clearDepth : NULL,
			    zs && work->clearsStencil ? &work->clearStencil : NULL, why, size) != 0) {
				if (work->splitZS != nil) {
					return NO;
				}
				rw_print("a pass that only clears: %s\n", why);
			}
		}
		first = NO;
	} while (left != 0);
	return YES;
}

/*
 * (the K40's, 11-16) A refused piece of work LEFT OUT and the rest of the command buffer run. Apple's driver validates
 * nothing and runs a frame whatever is wrong in it; here one draw, dispatch or blit this driver refuses failed the
 * whole buffer -- a game with one unserved draw a frame would show none of its frames (the idea of hakios-metal's
 * setSkipRefused, oosexgang 210b145). The reason is said (the first 20 in a process, then every 500th) and the
 * buffer's error taken back; a refused draw's pass still gets its load actions. Not for a lack of memory, and not with
 * boot-arg metal_strict=1. YES: go on with the next work.
 */
- (BOOL)aliothSkipRefused:(id)item why:(const char *)why
{
	static unsigned skipped;

	if (alioth_strict() || strstr(why, "no memory") != NULL || strstr(why, "out of memory") != NULL) {
		return NO;
	}
	[_error release];
	_error = nil;
	_status = RW_CB_COMMITTED;
	unsigned n = __atomic_add_fetch(&skipped, 1, __ATOMIC_RELAXED);

	if (n <= 20 || n % 500 == 0) {
		rw_print("left out of its command buffer (refused work no. %u in this process; metal_strict=1 fails the "
		         "buffer instead): %s\n", n, why);
	}
	if ([item isKindOfClass:[AliothMetalWork class]]) {
		AliothMetalWork *work = item;

		if (work->render != nil && (work->clears || work->clearMask != 0 || work->clearsDepth || work->clearsStencil)) {
			char clearWhy[512] = { 0 };

			if (![self aliothClearPass:work why:clearWhy size:sizeof(clearWhy)]) {
				if (work->splitZS != nil) {
					RW_AGAIN("a refused draw's split depth/stencil clear: %s\n", clearWhy);
					[self failWith:clearWhy];
					return NO;
				}
				rw_print("a refused draw's clear: %s\n", clearWhy);
			}
		}
	}
	return YES;
}

/* Metal's own rule, kept: the recorded dispatches run here and not when they were encoded. */
- (void)aliothRun
{
	HM_SCOPE(HM_RUN);
	char why[512] = { 0 };
	uint64_t committed = mach_absolute_time();

	_kernelStart = committed;
	/* (2026-12-22, metal_gpu_times=1) where this buffer's own submissions will begin (rwa_submit_mark) */
	if (alioth_w11.gpu_times && mesa.submit_mark != NULL) {
		_submitMark = mesa.submit_mark([[_queue device] mesaDevice]);
	}
	alioth_stat(ST_ENCODE, _created);
	_status = RW_CB_COMMITTED;
	/* (12-09, metal_nocopy=1) the mirrors it uses filled from the caller's memory first; looked for only while any live */
	if (__atomic_load_n(&alioth_mirrors, __ATOMIC_RELAXED) != 0) {
		[self aliothMirrorsIn];
	}
	alioth_running++;
	/*
	 * (11-19) A draw or a dispatch -- nearly every item -- is an AliothMetalWork exactly (it has no subclasses; the
	 * queries, blits and signals are classes of their own): known by its class alone, without the three
	 * -isKindOfClass: and three +class sends each item took on its way to the draw.
	 */
	Class work_class = [AliothMetalWork class];
	Class split_class = [AliothMetalSplitZS class];

	for (id item in _work) {
		AliothMetalWork *work = item;

		/* (12-10, W10 P4.2, metal_nocopy=1) a no-copy buffer and a texture over it among its mirrors: kept in step */
		if (_mirrorSync) {
			[self aliothMirrorStep:item];
		}
		Class cls = object_getClass(item);
		if (cls == work_class) {
			goto a_work;
		}
		if (cls == split_class) {
			if (![(AliothMetalSplitZS *)item finish:why size:sizeof(why)]) {
				RW_AGAIN("a pass's separate depth/stencil store: %s\n", why);
				[self failWith:why];
				goto done;
			}
			continue;
		}
		if ([item isKindOfClass:[AliothMetalQuery class]]) {
			[self aliothQueryStep:item];
			continue;
		}
		if ([item isKindOfClass:[AliothMetalBlit class]]) {
			if (![self runBlit:item why:why size:sizeof(why)]) {
				rw_print("the blit failed: %s\n", why);
				if ([self aliothSkipRefused:item why:why]) {
					continue;
				}
				goto done;
			}
			continue;
		}
		if ([item isKindOfClass:[AliothMetalSignal class]]) {
			AliothMetalSignal *s = item;
			struct rwa_device *device = [[_queue device] mesaDevice];

			if (s->wait) {
				uint64_t now;

				@synchronized (s->event) {
					now = s->event->value;
				}
				if (now < s->value) {
					RW_ONCE("a command buffer waits for an event value that is not signalled yet; this "
						"driver runs a buffer's work at -commit and goes on without it\n");
				}
				continue;
			}
			/*
			 * What came before the signal, finished on the GPU: that is what the value says. (The K40's) It was
			 * waited for HERE, which makes the GPU and the processor take turns for a renderer that signals an
			 * event at every frame's end (VectorKit's buffers waited inside -commit once each, 3 ms, 186 in 2 s --
			 * signals or blits; metal_stats=1 now counts the two apart). Now the signals are set in the buffer's
			 * order once its fence has been paid, off this thread (-aliothDeliverHandlers): later than the point
			 * Metal names, never before the work it stands for.
			 */
			alioth_stat(ST_SIGNAL, alioth_stat_now());
			(void)device;
			if (_signals == nil) {
				_signals = [[NSMutableArray alloc] init];
			}
			[_signals addObject:s];
			continue;
		}
		/* (2026-12-10, W10 P7.1) metal_strict=1: a feature an encoder refused fails the buffer here, by name */
		if ([item isKindOfClass:[AliothMetalRefusal class]]) {
			rw_print("%s: the command buffer fails\n", ((AliothMetalRefusal *)item)->why);
			[self failWith:((AliothMetalRefusal *)item)->why];
			goto done;
		}
	a_work:
		if (work->render != nil) {
			if (![self runDraw:work why:why size:sizeof(why)]) {
				if ([self aliothSkipRefused:work why:why]) {
					continue;
				}
				goto done;
			}
			continue;
		}
		if (work->clearOnly) {
			if (![self aliothClearPass:work why:why size:sizeof(why)]) {
				if (work->splitZS != nil) {
					RW_AGAIN("a pass that only clears split depth/stencil: %s\n", why);
					[self failWith:why];
					goto done;
				}
				rw_print("a pass that only clears: %s\n", why);
			}
			continue;
		}
		/* (the K40's, 11-16) a pass's depth/stencil whose store actions let it go (-endEncoding) */
		if (work->discard) {
			struct rwa_device *device = [[_queue device] mesaDevice];

			if (device != NULL && mesa.texture_discard != NULL &&
			    mesa.texture_discard(device, [work->depth mesaTexture], why, sizeof(why)) != 0) {
				RW_ONCE("a pass's DontCare store: %s\n", why);
			}
			continue;
		}
		struct rwa_buffer *buffers[RW_MAX_BUFFERS] = { NULL };
		struct rwa_texture *textures[RW_MAX_BUFFERS] = { NULL };
		struct rwa_sampler *samplers[RW_MAX_BUFFERS] = { NULL };
		/* Metal's one [[buffer(n)]] table, passed BOTH ways: `buffers` is what is
		 * bound at each index, `table` is the same thing with Metal's own offset
		 * beside it, and the library takes from each side what that side owns -- an
		 * argument buffer's encoding offset and a buffer argument's own offset come
		 * from the table, and which an index is nobody but the shader knows. */
		struct rwa_buffer_bind table[RW_MAX_BUFFERS] = { { NULL, 0 } };

		for (unsigned i = 0; i < work->count; i++) {
			buffers[i] = [work->buffers[i] mesaBuffer];
			table[i].buffer = buffers[i];
			table[i].offset = work->bufferOffsets[i];
			if (buffers[i] == NULL && work->buffers[i] != nil) {
				rw_print("buffer %u of this dispatch did not come "
				         "from the compiler library, so it cannot be bound\n", i);
			}
		}
		for (unsigned i = 0; i < work->textureCount; i++) {
			textures[i] = [work->textures[i] mesaTexture];
		}
		for (unsigned i = 0; i < work->samplerCount; i++) {
			samplers[i] = [work->samplers[i] mesaSampler];
		}
		struct rwa_bindings bindings = {
			.buffers = buffers, .buffer_count = work->count,
			.textures = textures, .texture_count = work->textureCount,
			.samplers = samplers, .sampler_count = work->samplerCount,
		};

		/* (the K40's) an indirect dispatch's grid, read now: after the GPU's writes to its buffer, so a grid a
		 * kernel wrote earlier in this buffer is the grid run (-dispatchThreadgroupsWithIndirectBuffer:...) */
		if (work->indirectBuffer != nil) {
			const char *base = alioth_gpu_bytes(work->indirectBuffer);     /* (12-09: a mirror's GPU copy) */

			if (base == NULL || work->indirectOffset % 4 != 0 ||
			    work->indirectOffset + 12 > [work->indirectBuffer length]) {
				snprintf(why, sizeof(why), "an indirect dispatch whose grid (3 words at %lu) is not in its "
					 "buffer", (unsigned long)work->indirectOffset);
				[self failWith:why];
				goto done;
			}
			if (![self aliothWaitForWrites:work->indirectBuffer why:why size:sizeof(why)]) {
				[self failWith:why];
				goto done;
			}
			const uint32_t *g = (const uint32_t *)(base + work->indirectOffset);

			work->groups[0] = g[0];
			work->groups[1] = g[1];
			work->groups[2] = g[2];
			work->indirectBuffer = nil;     /* (read once) */
			if (g[0] == 0 || g[1] == 0 || g[2] == 0) {
				continue;       /* no threadgroups: Metal runs nothing, and so does this */
			}
		}

		/* (the K40's) the threadgroup buffers' sizes for this dispatch, kept on the pipeline by the library --
		 * (11-18) every index given (rwa_compute_set_threadgroup_bytes_at); a library without it takes index 0 */
		{
			BOOL tg_failed = NO;

			for (unsigned i = 0; i < 8 && !tg_failed; i++) {
				if (work->threadgroupBytes[i] == 0) {
					continue;
				}
				if (mesa.compute_threadgroup_bytes_at != NULL) {
					tg_failed = mesa.compute_threadgroup_bytes_at([work->pipeline compute], i,
					    work->threadgroupBytes[i], why, sizeof(why)) != 0;
				} else if (i == 0 && mesa.compute_threadgroup_bytes != NULL) {
					tg_failed = mesa.compute_threadgroup_bytes([work->pipeline compute],
					    work->threadgroupBytes[0], why, sizeof(why)) != 0;
				}
			}
			if (tg_failed) {
				rw_print("the dispatch's threadgroup memory: %s\n", why);
				[self failWith:why];
				goto done;
			}
		}
		/* rwa_dispatch_buffers when the library has it, which is the same call with
		 * Metal's offsets passed as well; a library too old to have it is used
		 * through rwa_dispatch, and then a kernel with a set is refused by name
		 * there and every offset is read as zero -- which is what an older library
		 * did with one in any case, out loud. */
		/* (the K40's, 11-17) a piece of a non-uniform grid by rwa_dispatch_base, at its first thread -- or by
		 * rwa_dispatch_grid with the whole grid's shape, every piece of it (the base-0 one too) */
		BOOL piece = (work->gridBase[0] | work->gridBase[1] | work->gridBase[2]) != 0;
		BOOL whole = work->gridThreads[0] != 0;
		int rc = whole && mesa.dispatch_grid != NULL
			    ? mesa.dispatch_grid([work->pipeline compute], &bindings, table, work->count, work->groups,
						 work->size, work->gridBase, work->gridThreads, work->gridSize, why,
						 sizeof(why))
			    : piece && mesa.dispatch_base != NULL
			    ? mesa.dispatch_base([work->pipeline compute], &bindings, table, work->count, work->groups,
						 work->size, work->gridBase, why, sizeof(why))
			    : mesa.dispatch_buffers != NULL
			    ? mesa.dispatch_buffers([work->pipeline compute], &bindings,
						    table, work->count, work->groups,
						    work->size, why, sizeof(why))
			    : mesa.dispatch([work->pipeline compute], &bindings, work->groups,
					    work->size, why, sizeof(why));
		if (rc != 0) {
			rw_print("the dispatch failed: %s\n", why);
			if ([self aliothSkipRefused:work why:why]) {
				continue;
			}
			_error = [[NSError errorWithDomain:@"AliothMetal" code:2
						  userInfo:@{ NSLocalizedDescriptionKey:
							      [NSString stringWithUTF8String:why] }]
				     retain];
			_status = RW_CB_ERROR;
			goto done;
		}
	}
	_status = RW_CB_SCHEDULED;   /* submitted; the fence below is what makes it completed */
done:
	alioth_running--;
	if (_mirrorSync) {
		[self aliothMirrorSyncEnd];     /* (12-10, W10 P4.2: what is copied back, before anyone can) */
	}
	if (_activeQuery != nil) {
		[self aliothQueryStep:nil];     /* (a pass left with its query running: ended with the buffer's work) */
	}
	alioth_stat(ST_RUN, committed);
	/* The queue's slot goes back here and on every way out of this method, a failed draw
	 * included: a buffer that errored is as finished as one that drew, and a slot kept
	 * because of an error would turn one bad draw into a queue that blocks for ever. */
	[self aliothReturnSlot];
	/* and only then the handlers, so that a handler which makes the next command buffer
	 * is not waiting for a slot this one still holds */
	[self aliothDeliverHandlers];
	alioth_stats_commit();
	if (alioth_draw_phases) {
		alioth_phases_commit();         /* (2026-12-23) metal_draw_phases=1 */
	}
	/* (the K40's) scheduled, for -waitUntilScheduled and -waitUntilCompleted: its work is with the GPU */
	if (!_ran) {
		_ran = YES;
		dispatch_group_leave(_ranGroup);
	}
}

/* A draw, built out of what the encoder recorded. Separate from the dispatch loop because the
 * two have different bindings -- a draw has them per stage -- and folding them together would
 * mean a struct whose fields mean different things depending on a flag. */
/*
 * (the K40's, 11-16) boot-arg metal_tile_skip=PREFIX[,PREFIX...] (a test road): in a pass resolved in the tiles into an
 * IOSurface, the draws whose pipeline label begins with one of these are left out (a pass's first draw, which carries
 * its clears, never is). Flutter's on-screen pass so resolved is lost whole whenever freedreno bins it in hardware
 * (rounds b16-b24) while System Check's passes of every shape tried bin fine: leaving out one kind of Flutter's draws at
 * a time names the kind that empties the binning.
 */
static BOOL
alioth_tile_skips(NSString *label)
{
	static dispatch_once_t once;
	static char prefixes[8][48];
	static unsigned count;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;
		const char *at;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0 || (at = strstr(args, "metal_tile_skip=")) == NULL) {
			return;
		}
		at += strlen("metal_tile_skip=");
		while (*at != '\0' && *at != ' ' && count < 8) {
			size_t n = 0;

			while (at[n] != '\0' && at[n] != ' ' && at[n] != ',' && n + 1 < sizeof(prefixes[0])) {
				prefixes[count][n] = at[n] == '_' ? ' ' : at[n];       /* (a space in a label: written _) */
				n++;
			}
			prefixes[count][n] = '\0';
			if (n != 0) {
				rw_print("metal_tile_skip: draws of pipelines labelled \"%s...\" left out of passes resolved in the "
				    "tiles into IOSurfaces (a test road)\n", prefixes[count]);
				count++;
			}
			at += n;
			while (*at != '\0' && *at != ' ' && *at != ',') {
				at++;
			}
			if (*at == ',') {
				at++;
			}
		}
	});
	if (count == 0 || label == nil) {
		return NO;
	}
	const char *l = [label UTF8String];

	for (unsigned i = 0; i < count; i++) {
		/* ("*": every draw -- and the pass's first, which keeps its clears, drawn into one pixel only: runDraw) */
		if (strcmp(prefixes[i], "*") == 0 || (l != NULL && strncmp(l, prefixes[i], strlen(prefixes[i])) == 0)) {
			return YES;
		}
	}
	return NO;
}

/* (11-19) Whether metal_tile_skip= is there at all: runDraw asks this first, before the four sends the test takes. */
static BOOL
alioth_tile_skip_any(void)
{
	static dispatch_once_t once;
	static BOOL any;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		any = sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "metal_tile_skip=") != NULL;
	});
	return any;
}

/*
 * (2026-12-23) boot-arg metal_skip_draws=PREFIX[,PREFIX...] (at most 8; a space in a label written _): A TEST ROAD, off
 * by default -- every draw whose render pipeline's label begins with one of them is left out, in any pass (a draw that
 * carries its pass's clears is drawn all the same: the clears would go with it). Made for Yamanote Rush's GPU hang,
 * which comes in the first command buffer that draws with "YR/CabGlass" (the cab's window, met when the camera enters
 * the cab) and in no buffer without it: metal_skip_draws=YR/CabGlass says whether that pipeline's draw is what hangs.
 * The first draw left out of each prefix is said once.
 */
static unsigned
alioth_draw_skip_index(NSString *label)
{
	static dispatch_once_t once;
	static char prefixes[8][48];
	static unsigned count;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;
		const char *at;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0 || (at = strstr(args, "metal_skip_draws=")) == NULL) {
			return;
		}
		at += strlen("metal_skip_draws=");
		while (*at != '\0' && *at != ' ' && count < 8) {
			size_t n = 0;

			while (at[n] != '\0' && at[n] != ' ' && at[n] != ',' && n + 1 < sizeof(prefixes[0])) {
				prefixes[count][n] = at[n] == '_' ? ' ' : at[n];
				n++;
			}
			prefixes[count][n] = '\0';
			if (n != 0) {
				rw_print("metal_skip_draws: draws of pipelines labelled \"%s...\" are left out (a test road)\n",
				    prefixes[count]);
				count++;
			}
			at += n;
			while (*at != '\0' && *at != ' ' && *at != ',') {
				at++;
			}
			if (*at == ',') {
				at++;
			}
		}
	});
	if (count == 0 || label == nil) {
		return 0;
	}
	const char *l = [label UTF8String];

	for (unsigned i = 0; i < count && l != NULL; i++) {
		if (strncmp(l, prefixes[i], strlen(prefixes[i])) == 0) {
			return i + 1;
		}
	}
	return 0;
}

/* (metal_skip_draws=) whether it is there at all: asked once, so that a draw without it tests one flag */
static BOOL
alioth_draw_skip_any(void)
{
	static dispatch_once_t once;
	static BOOL any;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		any = sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "metal_skip_draws=") != NULL;
	});
	return any;
}

- (BOOL)runDraw:(AliothMetalWork *)work why:(char *)why size:(size_t)size
{
	/* (metal_tile_skip=*: the pass's first draw, which carries its clears, into the top-left pixel only) */
	static const unsigned one_pixel[4] = { 0, 0, 1, 1 };
	BOOL pixel_only = NO;
	/* (2026-12-23) metal_draw_phases=1: this method's own part, then the call (alioth_phase_draw) */
	uint64_t phase_began = alioth_draw_phases ? mach_absolute_time() : 0;

	/* (2026-12-23) metal_skip_draws=PREFIX,...: a test road (alioth_draw_skip_index above) */
	if (alioth_draw_skip_any() && !work->clears && !work->clearsDepth && !work->clearsStencil) {
		unsigned skip = alioth_draw_skip_index([work->render label]);

		if (skip != 0) {
			static unsigned said;   /* (a bit a prefix) */

			if (!(__atomic_fetch_or(&said, 1u << (skip - 1), __ATOMIC_RELAXED) & (1u << (skip - 1)))) {
				rw_print("metal_skip_draws: the first draw of \"%s\" left out\n", [[work->render label] UTF8String]);
			}
			return YES;
		}
	}

	if (work->tileMask != 0 && alioth_tile_skip_any() && [work->color[0] isKindOfClass:[AliothMetalTexture class]] &&
	    [(AliothMetalTexture *)work->color[0] aliothImported] && alioth_tile_skips([work->render label])) {
		if (!work->clears && !work->clearsDepth && !work->clearsStencil) {
			return YES;
		}
		pixel_only = alioth_tile_skips(@"*");  /* (true only when the list has "*": no label begins with it) */
	}
	/*
	 * (11-19) The tables are filled below for every index up to their counts, and the library reads none past its
	 * count (an index is checked against buffer_count / texture_count / sampler_count, a stream against
	 * vertex_stream_count) -- so only what a vertex loop may leave unwritten is zeroed: the vertex buffers' and the
	 * vertex table's indices, and the streams up to the larger count. Until 11-18 all ten tables, ~3 KB, were zeroed
	 * at every draw (~31700 a second in Flutter's frame test). The pipeline's stream mask and count: asked once.
	 */
	/* (2026-12-10, W11 A2) metal_draw_lean=1: the pipeline's and every resource's library pointer read out of our own
	 * objects (alioth_render_parts, alioth_rwa_*: one load each where a message was) */
	const BOOL lean = alioth_draw_lean;
	unsigned stream_mask, stream_count;
	struct rwa_render *lib_render = NULL;

	if (lean) {
		lib_render = alioth_render_parts(work->render, &stream_mask, &stream_count);
	} else {
		stream_mask = [work->render vertexStreamMask];
		stream_count = [work->render vertexStreamCount];
	}

	if (stream_count > RW_MAX_BUFFERS) {
		snprintf(why, size, "this pipeline fetches from %u vertex stream slots and this driver's table holds %u",
		         stream_count, RW_MAX_BUFFERS);
		[self failWith:why];
		return NO;
	}
	unsigned vertex_count = MIN(work->vertexBufferCount, (unsigned)RW_MAX_BUFFERS);
	struct rwa_texture *color[8];
	struct rwa_buffer *vertex_buffers[RW_MAX_BUFFERS];
	struct rwa_vertex_stream vertex_streams[RW_MAX_BUFFERS];
	struct rwa_buffer *fragment_buffers[RW_MAX_BUFFERS];
	struct rwa_texture *fragment_textures[RW_MAX_BUFFERS];
	struct rwa_sampler *fragment_samplers[RW_MAX_BUFFERS];
	struct rwa_texture *vertex_textures[RW_MAX_BUFFERS];     /* (the K40's) the vertex stage's */
	struct rwa_sampler *vertex_samplers[RW_MAX_BUFFERS];
	/* and Metal's own table for each stage: the same entries as the arrays above with
	 * the OFFSET beside each, which rwa_bindings has nowhere to put. One array for
	 * both of the things an offset means -- which encoding of an argument buffer, and
	 * which block of a buffer argument -- because Metal has one call behind both. */
	struct rwa_buffer_bind vertex_table[RW_MAX_BUFFERS];
	struct rwa_buffer_bind fragment_table[RW_MAX_BUFFERS];

	memset(vertex_buffers, 0, sizeof(vertex_buffers[0]) * vertex_count);
	memset(vertex_table, 0, sizeof(vertex_table[0]) * vertex_count);
	memset(vertex_streams, 0, sizeof(vertex_streams[0]) * MAX(vertex_count, stream_count));

	if (mesa.render_draw == NULL) {
		snprintf(why, size, "this compiler library can compute but not yet draw");
		[self failWith:why];
		return NO;
	}
	/* (the K40's) An indirect draw whose arguments the GPU reads itself (rwa_draw.indirect_buffer, a library with
	 * RWA_DRAW_INDIRECT): nothing waits, as in Metal. An indexed one from an index-buffer offset other than 0 has no
	 * such form in Gallium and takes the road below. */
	struct rwa_buffer *gpu_indirect = NULL;

	if (work->indirectBuffer != nil && mesa.draw_features != NULL && (mesa.draw_features() & 1u) &&
	    (work->indexBuffer == nil || work->indexBufferOffset == 0)) {
		gpu_indirect = [work->indirectBuffer respondsToSelector:@selector(mesaBuffer)] ?
		    [work->indirectBuffer mesaBuffer] : NULL;
	}
	/* (the K40's) An indirect draw's arguments, read NOW: what came before it in this buffer finished on the GPU
	 * first, so a count a kernel wrote is the count drawn (see -drawPrimitives:indirectBuffer:...). Then the same
	 * road as any draw, with the numbers in the work. */
	if (work->indirectBuffer != nil && gpu_indirect == NULL) {
		BOOL indexed = work->indexBuffer != nil;
		NSUInteger words = indexed ? 5 : 4;
		const char *base = alioth_gpu_bytes(work->indirectBuffer);     /* (12-09: a mirror's GPU copy) */

		if (base == NULL || work->indirectOffset % 4 != 0 ||
		    work->indirectOffset + words * 4 > [work->indirectBuffer length]) {
			snprintf(why, size, "an indirect draw whose arguments (%lu words at %lu) are not in its buffer",
			         (unsigned long)words, (unsigned long)work->indirectOffset);
			[self failWith:why];
			return NO;
		}
		/* (only that buffer's writes since 11-09; it was a finish of everything) */
		if (![self aliothWaitForWrites:work->indirectBuffer why:why size:size]) {
			[self failWith:why];
			return NO;
		}
		const uint32_t *a = (const uint32_t *)(base + work->indirectOffset);

		if (a[0] == 0 || a[1] == 0) {
			return YES;     /* no vertices or no instances: Metal draws nothing, and so does this */
		}
		work->vertexCount = a[0];
		work->instanceCount = a[1];
		if (indexed) {
			unsigned index_bytes = work->indexType == MTLIndexTypeUInt32 ? 4 : 2;

			work->indexBufferOffset += (size_t)a[2] * index_bytes;
			work->baseVertex = (int)a[3];
			work->baseInstance = a[4];
		} else {
			work->vertexStart = a[2];
			work->baseInstance = a[3];
		}
		work->indirectBuffer = nil;     /* (read once: a second -commit of this work is not Metal's) */
	}
	for (unsigned i = 0; i < work->colorCount; i++) {
		color[i] = lean ? alioth_rwa_texture(work->color[i]) : [work->color[i] mesaTexture];
	}
	/*
	 * Metal's one vertex buffer table, split in two by the pipeline's own mask: an index
	 * the vertex descriptor fetches attributes from is a STREAM, with its offset, and
	 * every other index is a [[buffer(n)]] ARGUMENT of the vertex stage. The library
	 * refuses a descriptor that claims an index the module also reads as a buffer
	 * (air_metal.h), so the two sets cannot overlap and this split cannot drop a
	 * binding.
	 *
	 * The offset is honoured on the stream side and still unimplemented on the argument
	 * side, and that asymmetry is said out loud rather than left in a comment: the
	 * library takes a stream's offset as Metal's own `offset:` and rwa_bindings has
	 * nowhere to put one.
	 */
	for (unsigned i = 0; i < work->vertexBufferCount; i++) {
		/* Metal's own offset, for whichever of the other two things index i is: an
		 * argument buffer (which encoding to read) or a buffer argument (which
		 * block). The library takes it from here and judges it there, where the
		 * shader's own address space is in hand; a stream's offset is the stream
		 * array's below and an index is never both. */
		/* (W11 A2: one read for the three uses below, metal_draw_lean=1) */
		struct rwa_buffer *vb = lean ? alioth_rwa_buffer(work->vertexBuffers[i]) : NULL;

		if (!(stream_mask & (1u << i))) {
			vertex_table[i].buffer = lean ? vb : [work->vertexBuffers[i] mesaBuffer];
			vertex_table[i].offset = work->vertexBufferOffsets[i];
		}
		if (i < RWA_MAX_VERTEX_BUFFERS && (stream_mask & (1u << i))) {
			vertex_streams[i].buffer = lean ? vb : [work->vertexBuffers[i] mesaBuffer];
			vertex_streams[i].offset = work->vertexBufferOffsets[i];
			if (work->vertexBuffers[i] != nil &&
			    vertex_streams[i].buffer == NULL) {
				snprintf(why, size, "the buffer bound as vertex stream %u did "
						    "not come from the compiler library, so "
						    "there is nothing to fetch vertices out "
						    "of", i);
				[self failWith:why];
				return NO;
			}
			continue;
		}
		vertex_buffers[i] = lean ? vb : [work->vertexBuffers[i] mesaBuffer];
	}
	for (unsigned i = 0; i < work->count; i++) {
		fragment_buffers[i] = lean ? alioth_rwa_buffer(work->buffers[i]) : [work->buffers[i] mesaBuffer];
		fragment_table[i].buffer = fragment_buffers[i];
		fragment_table[i].offset = work->bufferOffsets[i];
		if (work->buffers[i] != nil && fragment_buffers[i] == NULL) {
			snprintf(why, size, "the buffer bound at fragment buffer index %u did "
					    "not come from the compiler library, so there is "
					    "nothing to bind", i);
			[self failWith:why];
			return NO;
		}
	}
	for (unsigned i = 0; i < work->textureCount; i++) {
		fragment_textures[i] = lean ? alioth_rwa_texture(work->textures[i]) : [work->textures[i] mesaTexture];
	}
	for (unsigned i = 0; i < work->samplerCount; i++) {
		fragment_samplers[i] = lean ? alioth_rwa_sampler(work->samplers[i]) : [work->samplers[i] mesaSampler];
	}
	for (unsigned i = 0; i < work->vertexTextureCount; i++) {
		vertex_textures[i] = lean ? alioth_rwa_texture(work->vertexTextures[i]) :
		    [work->vertexTextures[i] mesaTexture];
	}
	for (unsigned i = 0; i < work->vertexSamplerCount; i++) {
		vertex_samplers[i] = lean ? alioth_rwa_sampler(work->vertexSamplers[i]) :
		    [work->vertexSamplers[i] mesaSampler];
	}
	struct rwa_draw draw = {
		.color = color,
		.color_count = work->colorCount,
		.clear_color = work->clears ? work->clearColor : NULL,
		/* The depth attachment, its two load actions, the state that was bound and
		 * the depth range of the viewport -- which is where the quad's own depth
		 * comes from, the generated vertex stage putting every corner at clip z = 0
		 * (-setViewport: has the whole of it). Without a viewport the contract's
		 * default [0, 1] applies and the quad sits at 0, the near plane. */
		.depth = lean ? alioth_rwa_texture(work->depth) : [work->depth mesaTexture],
		.clear_depth = work->clearsDepth ? &work->clearDepth : NULL,
		.clear_stencil = work->clearsStencil ? &work->clearStencil : NULL,
		.depth_stencil = lean ? alioth_rwa_depth_stencil(work->depthStencilState) :
		    [work->depthStencilState mesaDepthStencil],
		.stencil_reference = { work->stencilReference[0], work->stencilReference[1] },
		.depth_range = work->hasDepthRange ? work->depthRange : NULL,
		.vertex = {
			.buffers = vertex_buffers, .buffer_count = work->vertexBufferCount,
			.textures = vertex_textures, .texture_count = work->vertexTextureCount,
			.samplers = vertex_samplers, .sampler_count = work->vertexSamplerCount,
		},
		/* and the streams the layout fetches from, at Metal's own indices with
		 * Metal's own offsets; the count is what the library needs covered, which
		 * is the highest index the pipeline fetches from plus one. */
		.vertex_streams = vertex_streams,
		.vertex_stream_count = stream_count,
		.fragment = {
			.buffers = fragment_buffers, .buffer_count = work->count,
			.textures = fragment_textures, .texture_count = work->textureCount,
			.samplers = fragment_samplers, .sampler_count = work->samplerCount,
		},
		.primitive = work->primitive,
		.vertex_start = work->vertexStart,
		.vertex_count = work->vertexCount,
		/* The index buffer, by the same rule as every other resource here: it has to
		 * be one of ours, because what the library needs is the Gallium resource
		 * behind it and a buffer from the kernel path (or from another driver) has
		 * none. -mesaBuffer is nil for such a buffer, and nil here would be a draw
		 * the library reads as non-indexed -- the vertices in the wrong order, which
		 * is the one outcome worse than an error. So it is caught where the mapping
		 * fails and not left to the library, which has no way to tell the two apart. */
		.index_buffer = lean ? alioth_rwa_buffer(work->indexBuffer) : [work->indexBuffer mesaBuffer],
		.index_type = work->indexType,
		.index_buffer_offset = work->indexBufferOffset,
		.base_vertex = work->baseVertex,
		.instance_count = work->instanceCount,
		.base_instance = work->baseInstance,
		/* Metal's own table for each stage, at Metal's own indices: the offsets the
		 * arrays above have nowhere to put. The library takes an argument buffer's
		 * whole binding from here and a buffer argument's offset only, so the two
		 * readings cannot disagree -- and where both name a buffer it checks that
		 * they name the same one. */
		.vertex_buffer_table = vertex_table,
		.vertex_buffer_table_count = work->vertexBufferCount,
		.fragment_buffer_table = fragment_table,
		.fragment_buffer_table_count = work->count,
		.viewport = work->hasViewport ? work->viewport : NULL,
		.cull_mode = work->cullMode,
		.front_ccw = work->frontCCW,
		.scissor = pixel_only ? one_pixel : work->hasScissor ? work->scissor : NULL,
		.fill_lines = work->fillLines,
		/* (the K40's) the draws of this buffer batched into one pass; -commit's flush and fence, or
		 * -waitUntilCompleted's finish, say when they are done (each draw was waited for, 40 frames a second) */
		.keep_bound = 1,
		.blend_color = work->blendColor,
		.depth_bias = work->depthBias,
		.indirect_buffer = gpu_indirect,
		.indirect_offset = gpu_indirect != NULL ? work->indirectOffset : 0,
		/* (the K40's, 11-16) each attachment's own clear colour; MTLDepthClipModeClamp */
		.clear_colors = work->clearMask != 0 ? &work->clearColors[0][0] : NULL,
		.clear_color_mask = work->clearMask,
		.depth_clamp = work->depthClamp ? 1 : 0,
		/* (the K40's, 11-16) multisample resolved in the tiles (alioth_tile_resolve_fits) */
		.tile_resolve_mask = work->tileMask,
		.tile_samples = work->tileSamples,
		/* (2026-12-12, S2.1) the descriptor's renderTargetWidth / Height: the library reads them only with
		 * metal_mixed_sizes=1 (HAKIOS_METAL_MIXED_SIZES), and only a library that has the field (draw_features) */
		.render_width = work->renderWidth,
		.render_height = work->renderHeight,
	};

	if (work->indexBuffer != nil && draw.index_buffer == NULL) {
		snprintf(why, size, "the index buffer of this draw did not come from the "
		         "compiler library, so there is nothing to read the indices out of");
		[self failWith:why];
		return NO;
	}
	if (work->splitZS != nil) {
		BOOL previouslyFailed = work->splitZS->prepareFailed;
		draw.depth = [work->splitZS prepare:why size:size];
		if (draw.depth == NULL) {
			if (!previouslyFailed) {
				RW_AGAIN("a pass's separate depth/stencil prepare: %s\n", why);
			}
			[self failWith:why];
			return NO;
		}
	}

	/* (2026-12-10, W11 A1: the clock read only for metal_stats=1 -- it was one read a draw whatever the switch said) */
	uint64_t drawn = alioth_stat_now();
	/* (2026-12-23) metal_draw_phases=1: the pipeline asked for its library pointer (a message without
	 * metal_draw_lean=1) first, so that the call is the call */
	struct rwa_render *call_render = lean ? lib_render : [work->render render];
	uint64_t phase_called = alioth_draw_phases ? mach_absolute_time() : 0;

	if (mesa.render_draw(call_render, &draw, why, size) != 0) {
		rw_print("the draw failed: %s\n", why);
		[self failWith:why];
		return NO;
	}
	if (alioth_draw_phases) {
		alioth_phase_draw(phase_began, phase_called, mach_absolute_time());
	}
	alioth_stat(ST_DRAW, drawn);
	return YES;
}

- (void)failWith:(const char *)reason
{
	_error = [[NSError errorWithDomain:@"AliothMetal" code:4
				  userInfo:@{ NSLocalizedDescriptionKey:
					      [NSString stringWithUTF8String:reason] }] retain];
	_status = RW_CB_ERROR;
}

/* (the K40's) What the GPU has been given so far that writes `buffer`, finished, so the processor can read what a kernel
 * left there (an indirect draw's or dispatch's arguments): that buffer's own wait when it is the library's
 * (rwa_buffer_wait), else everything. NO and why. */
- (BOOL)aliothWaitForWrites:(id)buffer why:(char *)why size:(size_t)size
{
	struct rwa_device *device = [[_queue device] mesaDevice];
	struct rwa_buffer *mb = [buffer respondsToSelector:@selector(mesaBuffer)] ? [buffer mesaBuffer] : NULL;

	if (mb != NULL && mesa.buffer_wait != NULL) {
		return mesa.buffer_wait(mb, 0, why, size) == 0;
	}
	return device == NULL || alioth_finish(device, why, size) == 0;
}

/*
 * (the K40's) Once the GPU is done with this buffer, before anyone is told: every shadow texture it drew or computed
 * into, or blitted to, written back into the IOSurface it stands in for (-[AliothMetalTexture aliothShadowSurface:...]),
 * so that what the surface's owner reads after a completed handler is what was drawn. A texture only sampled is left.
 */
- (void)aliothShadowsBack
{
	NSMutableSet *done = nil;

	if (__atomic_load_n(&alioth_shadows, __ATOMIC_RELAXED) == 0) {
		return;
	}
	for (id item in _work) {
		id candidates[RW_MAX_BUFFERS + 9];
		unsigned n = 0;

		if ([item isKindOfClass:[AliothMetalWork class]]) {
			AliothMetalWork *w = item;

			if (w->pipeline != nil) {
				for (unsigned i = 0; i < w->textureCount && n < RW_MAX_BUFFERS; i++) {
					candidates[n++] = w->textures[i];
				}
			} else {
				for (unsigned i = 0; i < w->colorCount && i < 8; i++) {
					candidates[n++] = w->color[i];
				}
				candidates[n++] = w->depth;
			}
		} else if ([item isKindOfClass:[AliothMetalBlit class]]) {
			candidates[n++] = ((AliothMetalBlit *)item)->destination;
		}
		for (unsigned i = 0; i < n; i++) {
			AliothMetalTexture *root = [candidates[i] isKindOfClass:[AliothMetalTexture class]] ?
			    [candidates[i] aliothShadowRoot] : nil;

			if (root == nil || [done containsObject:root]) {
				continue;
			}
			[root aliothShadowWriteBack];
			if (done == nil) {
				done = [NSMutableSet set];
			}
			[done addObject:root];
		}
	}
}

/* (the K40's, 11-16) metal_drawable_peek=1 (alioth_peek): the first IOSurface this buffer drew or blitted into, read
 * once the GPU is done with it, with how many of the buffer's draws went into it and how many of those resolved in
 * the tiles (into it, or into a proxy a blit then copied into it) */
- (void)aliothPeekBack
{
	void *surface = NULL;
	id texture = nil;
	unsigned passes = 0, tiled = 0, facts_told = 0;
	NSCountedSet *labels = nil;
	NSMutableString *facts = nil;

	if (!alioth_peek_on() || !alioth_peek_due()) {
		return;
	}
	/* (the old road: a pass renders into a multisample texture and a resolve blit copies it into the surface -- its
	 * draws are the works into that blit's source, so they are counted as the surface's too) */
	NSMutableSet *sources = nil;

	for (id item in _work) {
		if ([item isKindOfClass:[AliothMetalBlit class]] && ((AliothMetalBlit *)item)->kind == ALIOTH_BLIT_RESOLVE) {
			id d = ((AliothMetalBlit *)item)->destination;

			if ([d isKindOfClass:[AliothMetalTexture class]] && [d aliothPeekSurface] != NULL &&
			    ((AliothMetalBlit *)item)->source != nil) {
				if (sources == nil) {
					sources = [NSMutableSet set];
				}
				[sources addObject:((AliothMetalBlit *)item)->source];
				if (surface == NULL) {
					surface = [d aliothPeekSurface];
					texture = d;
				}
			}
		}
	}
	for (id item in _work) {
		if ([item isKindOfClass:[AliothMetalWork class]]) {
			AliothMetalWork *w = item;

			if (w->pipeline != nil) {
				continue;
			}
			for (unsigned i = 0; i < w->colorCount && i < 8; i++) {
				void *s = [w->color[i] isKindOfClass:[AliothMetalTexture class]] ? [w->color[i] aliothPeekSurface] : NULL;

				if (s == NULL && w->color[i] != nil && [sources containsObject:w->color[i]]) {
					s = surface;    /* (an old-road pass into the surface: counted with it, its draws not tiled) */
				}
				if (s != NULL && (surface == NULL || s == surface)) {
					surface = s;
					texture = texture != nil ? texture : w->color[i];
					passes++;
					tiled += (w->tileMask >> i) & 1u;
					if (labels == nil) {
						labels = [NSCountedSet set];
						facts = [NSMutableString string];
					}
					[labels addObject:w->render != nil ? ([w->render label] ?: @"(no label)") :
					    w->clearOnly ? @"(clear only)" : @"(no pipeline)"];
					/* the pass's clear colour, and what its texture-sampling draws read (size, imported, the centre
					 * texel after the GPU), the first few */
					if (w->clears && facts_told < 6) {
						const float *cc = (w->clearMask & 1u) ? w->clearColors[0] : w->clearColor;

						[facts appendFormat:@"; clear R G B A %.2f %.2f %.2f %.2f", cc[0], cc[1], cc[2], cc[3]];
						facts_told++;
					}
					if (w->textureCount > 0 && facts_told < 6 && [w->textures[0] isKindOfClass:[AliothMetalTexture class]]) {
						id t = w->textures[0];
						uint8_t texel[8] = { 0 };
						NSUInteger tw = [t width], th = [t height];

						if ([t pixelFormat] == MTLPixelFormatBGRA8Unorm || [t pixelFormat] == MTLPixelFormatRGBA8Unorm) {
							[t getBytes:texel bytesPerRow:4 fromRegion:MTLRegionMake2D(tw / 2, th / 2, 1, 1) mipmapLevel:0];
						}
						[facts appendFormat:@"; %@ samples a %lux%lu format %lu%s, centre %u %u %u %u",
						    [w->render label] ?: @"(no label)", (unsigned long)tw, (unsigned long)th,
						    (unsigned long)[t pixelFormat], [(AliothMetalTexture *)t aliothImported] ? " (an IOSurface)" : "",
						    texel[0], texel[1], texel[2], texel[3]];
						facts_told++;
					}
				}
			}
		} else if ([item isKindOfClass:[AliothMetalBlit class]]) {
			id d = ((AliothMetalBlit *)item)->destination;
			void *s = [d isKindOfClass:[AliothMetalTexture class]] ? [d aliothPeekSurface] : NULL;

			if (s != NULL && (surface == NULL || s == surface)) {
				surface = s;
				texture = texture != nil ? texture : d;
				passes++;
			}
		}
	}
	if (surface != NULL) {
		NSMutableString *census = [NSMutableString string];
		NSArray *byCount = [[labels allObjects] sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
			NSUInteger ca = [labels countForObject:a], cb = [labels countForObject:b];

			return ca > cb ? NSOrderedAscending : ca < cb ? NSOrderedDescending : [a compare:b];
		}];

		for (NSString *l in byCount) {
			if ([census length] > 400) {
				[census appendString:@" ..."];
				break;
			}
			[census appendFormat:@"%@%@ x%lu", [census length] ? @", " : @"", l, (unsigned long)[labels countForObject:l]];
		}
		if ([facts length] != 0) {
			[census appendString:facts];
		}
		alioth_peek(surface, texture, passes, tiled, census);
	}
}

/*
 * (the K40's, 12-18) WHAT A BUFFER THE GPU DID NOT FINISH HELD, said under its "THE GPU DID NOT FINISH" line: its draws,
 * dispatches, clear-only passes and blits, and the labels of the pipelines it ran with the draws of each, in the order
 * first met. The ring runs in order, so the first such buffer of a process holds the submission the GPU stopped at (the
 * kernel's "the core has done N": N + 1) -- beside the kernel's "hung" and "THE SMMU REFUSED" lines, the pipelines to
 * look at. Yamanote Rush (12-18 night): six buffers not finished, and nothing said what they ran. Said only on that
 * failure, for the first three such buffers of a process; reads the recorded work, which the buffer keeps until it goes.
 */
- (void)aliothSayUnfinished
{
	static int said;
	NSMutableArray *order = [NSMutableArray array];
	NSCountedSet *labels = [NSCountedSet set];
	unsigned draws = 0, dispatches = 0, clears = 0, blits = 0;
	NSMutableString *list = [NSMutableString string];
	NSString *mine = [self label];

	if (__atomic_add_fetch(&said, 1, __ATOMIC_RELAXED) > 3) {
		return;
	}
	for (id item in _work) {
		if ([item isKindOfClass:[AliothMetalWork class]]) {
			AliothMetalWork *w = item;
			NSString *l;

			if (w->render != nil) {
				draws++;
				l = [w->render label] ?: @"(a render pipeline with no label)";
			} else if (w->pipeline != nil) {
				dispatches++;
				l = [w->pipeline label] ?: @"(a compute pipeline with no label)";
			} else {
				clears++;
				continue;
			}
			if ([labels countForObject:l] == 0) {
				[order addObject:l];
			}
			[labels addObject:l];
		} else if ([item isKindOfClass:[AliothMetalBlit class]]) {
			blits++;
		}
	}
	for (NSString *l in order) {
		if ([list length] > 700) {
			[list appendString:@", ..."];
			break;
		}
		[list appendFormat:@"%@%@ x%lu", [list length] ? @", " : @"", l, (unsigned long)[labels countForObject:l]];
	}
	rw_print("  ... that command buffer%s%s%s: %u draws, %u dispatches, %u passes that only clear, %u blits; its "
		 "pipelines in the order met, with their draws or dispatches: %s\n", mine != nil ? " (\"" : "",
		 mine != nil ? [mine UTF8String] : "", mine != nil ? "\")" : "", draws, dispatches, clears, blits,
		 [list length] ? [list UTF8String] : "none");
}

/* The fence is the whole point: a dispatch that the GPU does not finish must not read as a
 * result. air_run learned that the expensive way (docs/air.md section 5). */
- (void)waitUntilCompleted
{
	char why[512] = { 0 };

	if (_status == RW_CB_ERROR || _status == RW_CB_COMPLETED) {
		return;
	}
	uint64_t waited = mach_absolute_time();

	/* (the K40's) committed and not yet run -- buffers enqueued before it are still to come: its run first */
	if (_committed && !_ran) {
		dispatch_group_wait(_ranGroup, DISPATCH_TIME_FOREVER);
		if (_status == RW_CB_ERROR || _status == RW_CB_COMPLETED) {
			return;
		}
	}

	/* (the K40's) the wait already going on off this thread (-aliothDeliverHandlers): its end, not a second one */
	if (_done != nil) {
		dispatch_group_wait(_done, DISPATCH_TIME_FOREVER);
		alioth_stat(ST_WAIT, waited);
		return;
	}
	int finished = alioth_flush_wait([[_queue device] mesaDevice], why, sizeof(why));

	alioth_stat(ST_WAIT, waited);
	if (finished != 0) {
		rw_print("THE GPU DID NOT FINISH: %s\n", why);
		[self aliothSayUnfinished];
		_error = [[NSError errorWithDomain:@"AliothMetal" code:3
					  userInfo:@{ NSLocalizedDescriptionKey:
						      [NSString stringWithUTF8String:why] }] retain];
		[self aliothMirrorsBack:NO];
		_status = RW_CB_ERROR;
		return;
	}
	[self aliothShadowsBack];
	[self aliothMirrorsBack:YES];   /* (12-09, metal_nocopy=1) */
	_status = RW_CB_COMPLETED;   /* the fence has been paid, and only now */
	if (_gpuEnd == 0) {
		_gpuStart = _kernelEnd != 0 ? _kernelEnd : waited;
		_gpuEnd = mach_absolute_time();
	}
}

/* (the K40's) until it has run: its work submitted, in the queue's enqueue order (-aliothCommitInOrder:) -- until
 * 11-10 this returned at once, which was true only while every buffer ran at its own -commit */
- (void)waitUntilScheduled
{
	if (_committed && !_ran) {
		dispatch_group_wait(_ranGroup, DISPATCH_TIME_FOREVER);
	}
}

/*
 * (2026-12-06, R-9 G1) -commitAndWaitUntilSubmitted (<MTLCommandBufferSPI>; a BOOL, the byte -submitCommandBuffer:'s
 * block leaves). CoreAnimation's MetalContext::flush(true) sends it at every flush that waits -- most frames of a Metal
 * compositor -- and only when it answers NO falls back to -waitUntilScheduled. Apple's base (-[_MTLCommandBuffer commitAndWaitUntilSubmitted],
 * 0x181a362f4) is [self commit] and then [_queue submitCommandBuffer:self]: a dispatch_sync onto the queue's
 * _commandQueueDispatch and a walk of Apple's _pendingQueue, which this driver's -commit never fills -- Apple's queue
 * machinery on our queue, answering a BOOL about work it never saw. Here it is what the name says, by this driver's
 * own road: -commit, then the buffer's run waited for exactly as -waitUntilScheduled waits for it (its work handed to the
 * kernel, in the queue's enqueue order), so that the IOMFB swap CoreAnimation queues next cannot overtake the frame
 * (R-9 risk 2). YES: submitted -- a buffer that failed has run too, and -status / -error say how.
 *
 * With ca_metal=1 in backboardd the wait is bounded: a buffer not run after CA_METAL_HANG_S ends the process, so that
 * a compositor hung here counts as a strike like a crash, instead of a frozen screen that never would.
 */
- (BOOL)commitAndWaitUntilSubmitted
{
	/* (2026-12-12, S2.0 b) ca_metal_drill=hang / waithang: the first one, a compositor that hangs on purpose */
	if (alioth_ca_metal_armed && (alioth_ca_metal_drill == CA_DRILL_HANG || alioth_ca_metal_drill == CA_DRILL_WAITHANG) &&
	    __atomic_exchange_n(&alioth_ca_metal_drill_fired, 1, __ATOMIC_RELAXED) == 0) {
		if (alioth_ca_metal_drill == CA_DRILL_WAITHANG) {
			rw_print("ca_metal_drill=waithang: the first -commitAndWaitUntilSubmitted of the compositor waits for a "
			         "buffer it does not commit: the driver's %d s bound is to end backboardd\n", CA_METAL_HANG_S);
			if (dispatch_group_wait(_ranGroup, dispatch_time(DISPATCH_TIME_NOW,
			    (int64_t)CA_METAL_HANG_S * (int64_t)NSEC_PER_SEC)) != 0) {
				alioth_ca_metal_hung();
			}
		} else {
			rw_print("ca_metal_drill=hang: the first -commitAndWaitUntilSubmitted of the compositor never returns: the "
			         "render watchdog (ca_metal_watchdog=S) is to end backboardd; the drill does after %d s\n",
			         CA_METAL_DRILL_HANG_S);
			for (unsigned i = 0; i < CA_METAL_DRILL_HANG_S; i++) {
				sleep(1);
			}
			rw_print("ca_metal_drill=hang: %d s and backboardd still runs -- the render watchdog did not end it (not "
			         "on, or this wait is outside a frame): ended by the drill (abort), a strike\n", CA_METAL_DRILL_HANG_S);
			abort();
		}
	}
	[self commit];
	uint64_t began = alioth_stats_on ? mach_absolute_time() : 0;

	if (alioth_ca_metal_armed && _committed && !_ran &&
	    dispatch_group_wait(_ranGroup, dispatch_time(DISPATCH_TIME_NOW, (int64_t)CA_METAL_HANG_S * (int64_t)NSEC_PER_SEC)) != 0) {
		alioth_ca_metal_hung();
	}
	[self waitUntilScheduled];
	if (began != 0) {
		/* (2026-12-12, S2.0 d) the flushes that waited, for the "stats: ca:" line */
		uint64_t took = mach_absolute_time() - began, was = __atomic_load_n(&alioth_ca_counts[CA_WAITSUB_MAX],
		    __ATOMIC_RELAXED);

		alioth_ca_count(CA_WAITSUB, 1);
		alioth_ca_count(CA_WAITSUB_T, took);
		while (took > was && !__atomic_compare_exchange_n(&alioth_ca_counts[CA_WAITSUB_MAX], &was, took, false,
		    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		}
	}
	return YES;
}

/* (2026-12-06) Its deadline twin (0x181b1ecd4: -commitWithDeadline:, then the same -submitCommandBuffer:), the same way;
 * QuartzCore does not send it, Apple's base would run the same queue machinery for whoever does. */
- (BOOL)commitAndWaitUntilSubmittedWithDeadline:(NSUInteger)deadline
{
	[self commitWithDeadline:deadline];
	[self waitUntilScheduled];
	return YES;
}

/* (the K40's) Metal's base class answered 0 for all four (System Check metal.api, 11-09); engines time their GPU
 * frames with GPUStartTime / GPUEndTime (dynamic resolution, frame pacing). The GPU's own timestamps are not read: the
 * start is when the work was flushed or the queue's buffer before was seen done, whichever came later, the end when
 * this one was -- within the fence wait's wake-up of the GPU's own. */
/* Only the hardware interval, never the host fallback of GPUStartTime. */
- (uint64_t)aliothReplayGPUUs
{
	return _gpuOwnStart && _gpuOwnEnd > _gpuOwnStart ?
	    (uint64_t)(alioth_host_seconds(_gpuOwnEnd - _gpuOwnStart) * 1e6 + 0.5) : 0;
}
- (CFTimeInterval)kernelStartTime { return alioth_host_seconds(_kernelStart); }
- (CFTimeInterval)kernelEndTime   { return alioth_host_seconds(_kernelEnd); }
- (CFTimeInterval)GPUStartTime    { return alioth_host_seconds(_gpuStart); }
- (CFTimeInterval)GPUEndTime      { return alioth_host_seconds(_gpuEnd); }

/*
 * HANDLERS, AND WHERE THEY RUN.
 *
 * Both of these used to call the block the moment it was added -- which is before the work
 * the block is about, on whichever thread encoded it. That was defensible while the only
 * caller was this port's own test; it is not once backboardd is the caller, and it is the
 * other half of why the system sends -[MTLCommandQueueSPI setCompletionQueue:]: a daemon
 * says WHERE its completion handlers may run precisely because it must not have them on its
 * own thread.
 *
 * So handlers are kept and delivered where the work happens: -commit. A scheduled handler
 * is delivered as soon as the recorded work has been submitted, a completed handler after
 * the GPU fence has been paid for -- the fence is only taken when somebody is actually
 * waiting on one, because this driver's -commit is otherwise asynchronous and a fence
 * nobody asked for would cost every frame. A handler added after the fact is delivered at
 * once rather than dropped: Metal calls that undefined, and losing it would be the kind of
 * silence this driver is trying to stop having.
 */
- (void)aliothDeliver:(void (^)(id))handler
{
	dispatch_queue_t queue = [_queue aliothCompletionQueue];

	alioth_sw_count(SW_HANDLER, 1);
	if (queue != nil) {
		alioth_sw_count(SW_HANDLER_HOP, 1);
		/* dispatch_async copies the block, which retains both this buffer and the
		 * handler it carries, so the buffer outlives its own completion. */
		dispatch_async(queue, ^{ handler(self); });
		return;
	}
	handler(self);
}

/*
 * (2026-12-10, W11 A1) A buffer's handlers of one kind, in the order they were added. metal_few_hops=1: for a named
 * completion queue, two or more of them go there as ONE block that calls them in that order -- the same queue, the same
 * order, the same thread kind; one hop instead of one each (on a serial queue, as CoreAnimation's is, nothing else can
 * differ: they ran one after another there before too).
 */
- (void)aliothDeliverAll:(NSArray *)handlers
{
	NSUInteger count = [handlers count];
	dispatch_queue_t queue;

	if (count == 0) {
		return;
	}
	if (alioth_w11.few_hops && count > 1 && (queue = [_queue aliothCompletionQueue]) != nil) {
		alioth_sw_count(SW_HANDLER, count);
		alioth_sw_count(SW_HANDLER_HOP, 1);
		/* (the copied block retains the array and this buffer, as -aliothDeliver:'s does the handler) */
		dispatch_async(queue, ^{
			for (id handler in handlers) {
				((void (^)(id))handler)(self);
			}
		});
		return;
	}
	for (id handler in handlers) {
		[self aliothDeliver:(void (^)(id))handler];
	}
}

- (void)addScheduledHandler:(void (^)(id))handler
{
	if (handler == NULL) {
		return;
	}
	/* scheduled or further, an error included (3, 4, 5): the work this handler is about has
	 * already run, so it is delivered rather than kept */
	if (_status >= RW_CB_SCHEDULED) {
		[self aliothDeliver:handler];
		return;
	}
	if (_scheduled == nil) {
		_scheduled = [[NSMutableArray alloc] init];
	}
	[_scheduled addObject:[[handler copy] autorelease]];
}

- (void)addCompletedHandler:(void (^)(id))handler
{
	if (handler == NULL) {
		return;
	}
	/* (the K40's) added while the GPU wait off the encoding thread is still on: delivered after it, as promised */
	if (_done != nil && _status == RW_CB_SCHEDULED) {
		void (^copied)(id) = [[handler copy] autorelease];

		dispatch_group_notify(_done, [_queue aliothWaitQueue], ^{ [self aliothDeliver:copied]; });
		return;
	}
	if (_status >= RW_CB_SCHEDULED) {
		[self aliothDeliver:handler];
		return;
	}
	if (_completed == nil) {
		_completed = [[NSMutableArray alloc] init];
	}
	[_completed addObject:[[handler copy] autorelease]];
}

/* Called from the one place the work is done. The order is Metal's: scheduled first, then
 * the fence, then completed. */
- (void)aliothDeliverHandlers
{
	NSArray *scheduled = _scheduled;
	NSArray *completed = _completed;
	NSArray *signals = _signals;    /* (the K40's) events to set once the GPU is done (-commit) */

	_scheduled = nil;
	_completed = nil;
	_signals = nil;

	/*
	 * (the K40's) THE WORK SUBMITTED FIRST. The draws of a buffer are one batch now (rwa_draw.keep_bound) and
	 * nothing waits for each of them, so nothing would hand them to the GPU unless this did -- before anyone is told
	 * the buffer is scheduled: a present is one of those handlers, and the GPU's one ring in order is what puts this
	 * frame before the window server's reading of it. With a fence when completed handlers will wait on it.
	 */
	struct rwa_device *device = [[_queue device] mesaDevice];
	/*
	 * (the K40's) Every buffer is fenced and waited for off this thread, handlers or not. Until 11-09 only those with
	 * completed handlers or events were (and every one with metal_stats=1, which all of that day's rounds ran with):
	 * a buffer with neither was never seen finished, so its -status stayed Scheduled for good -- an engine that polls
	 * for Completed would wait for ever -- and its GPUStartTime / GPUEndTime were Metal's base class's 0.
	 */
	BOOL async = _status != RW_CB_ERROR && device != NULL && mesa.flush != NULL && mesa.fence_wait != NULL;
	void *fence = NULL;
	uint64_t flushed = mach_absolute_time();

	if (device != NULL && mesa.flush != NULL && _status != RW_CB_ERROR) {
		fence = mesa.flush(device, async ? 1 : 0);
		alioth_sw_count(SW_FLUSH, 1);
		/*
		 * (2026-12-10, W11 A1) metal_submit_now=1: THE WORK TO THE KERNEL NOW. rwa_flush flushes the context's batch,
		 * but freedreno keeps a submit of 30 buffers or fewer back to merge it with the next (should_defer,
		 * freedreno_ringbuffer_sp.c) and sends what it kept only at a larger submit or at a wait -- the wait queue's
		 * fence_finish for this buffer, which comes after the previous buffer's WAIT_FENCE has returned: the GPU may
		 * stand idle in between, and the send runs on the wait queue against this thread's next submit (psynch on
		 * freedreno's submit lock). rwa_fence_peek sends it here (its fence_finish of 0 flushes the kept submits; the
		 * question it then asks is answered from memory). Order is kept: the kept submits go in the order made, all
		 * before any later one, on the one ring; the fence and its wait below are the same as without the switch.
		 */
		if (async && fence != NULL && (alioth_w11.submit_now || alioth_w11.gpu_times) &&
		    mesa.fence_peek != NULL) {
			(void)mesa.fence_peek(device, fence);
			alioth_sw_count(SW_SENT, 1);
		}
		alioth_stat(ST_FLUSH, flushed);
		flushed = mach_absolute_time();
	}
	_kernelEnd = flushed;
	/* (metal_present_after_gpu=1: kept for after the fence below) */
	BOOL late = async && [scheduled count] > 0 && alioth_present_after_gpu();

	if (!late) {
		[self aliothDeliverAll:scheduled];      /* (W11 A1: one by one as before, unless metal_few_hops=1) */
		[scheduled release];
		scheduled = nil;
	}

	/*
	 * (the K40's) THE WAIT OFF THIS THREAD. A completed handler is a promise about the GPU, so it is kept only once
	 * the GPU has finished -- and that wait was made here, in -commit, so the thread that commits (SceneKit's and
	 * SpriteKit's render loop, an MTKView's draw) stood still for the whole of the GPU's work before it could encode
	 * the next frame: 39 frames a second on this driver where OpenGL ES made 60 (System Check, 2026-11-09). Now the
	 * work is flushed with a fence here and the queue's own serial queue waits on it, sets the status and delivers
	 * the handlers (on the application's completion queue if it named one), in commit order; -waitUntilCompleted
	 * waits for that. The wait touches no context (rwa_fence_wait), and everything that does is under alioth_gpu.
	 */
	if (async) {
		dispatch_group_t done = dispatch_group_create();

		_done = done;
		dispatch_group_enter(done);
		/* (2026-12-10, W11 A1) what follows the GPU's wait, apart from it: after the wait made below, or after a batch's
		 * (metal_wait_batch=1) -- `waited` and `why` are this buffer's own fence's either way, `end` when it was seen
		 * done. On the wait queue, in commit order. */
		void (^complete)(int, const char *, uint64_t) = ^(int waited, const char *why, uint64_t end) {
			alioth_stat(ST_GPU, flushed);
			/* (this queue's buffers are waited for in order, here: the one before was seen done at its end) */
			_gpuStart = MAX(flushed, _queue.aliothLastGPUEnd);
			_gpuEnd = end;
			_queue.aliothLastGPUEnd = end;
			/* (2026-12-22, metal_gpu_times=1) the GPU's own start and end of this buffer's submission,
			 * when it has them (set by the wait below just before this) */
			if (_gpuOwnEnd > _gpuOwnStart && _gpuOwnStart != 0) {
				/* (2026-12-23) Apple's order, kernelEndTime <= GPUStartTime <= GPUEndTime, and not
				 * after the buffer was seen done: the start no earlier than _kernelEnd (the work goes
				 * to the kernel at the commit, so the GPU can begin before that stamp is taken just
				 * after; graphics gate 1223-012531: metal.status, GPU start 11 us before it), the end
				 * no later than `end` (the offset's error; metal2vulkan times.rs clamps both) */
				uint64_t s = MAX(_gpuOwnStart, _kernelEnd), e = MIN(_gpuOwnEnd, end);

				_gpuStart = s;
				_gpuEnd = MAX(e, s);
			}
			if (late) {
				[self aliothDeliverAll:scheduled];
				[scheduled release];
			}
			/* (the events first, in the buffer's order: the GPU reached them before it finished the buffer;
			 * set on a failure too, so that nothing waits for ever on a value a broken buffer owed) */
			for (AliothMetalSignal *s in signals) {
				[s->event aliothSignal:s->value];
			}
			[signals release];
			if (waited != 0) {
				rw_print("THE GPU DID NOT FINISH: %s\n", why);
				[self aliothSayUnfinished];
				_error = [[NSError errorWithDomain:@"AliothMetal" code:3
							  userInfo:@{ NSLocalizedDescriptionKey:
								      [NSString stringWithUTF8String:why] }] retain];
				[self aliothMirrorsBack:NO];
				_status = RW_CB_ERROR;
			} else {
				[self aliothShadowsBack];
				[self aliothMirrorsBack:YES];   /* (12-09, metal_nocopy=1: before anyone hears it is done) */
				[self aliothPeekBack];
			}
			[self aliothQueriesBack:waited == 0];
			if (waited == 0) {
				_status = RW_CB_COMPLETED;
			}
			[self aliothDeliverAll:completed];
			[completed release];
			dispatch_group_leave(done);
		};

		if (alioth_w11.wait_batch) {
			/* (copied there; a presenting buffer that waits for its GPU ends its batch: -aliothAwait:... says why) */
			[_queue aliothAwait:fence device:device cut:late then:complete];
			return;
		}
		alioth_sw_count(SW_HOP, 1);
		dispatch_async([_queue aliothWaitQueue], ^{
			char why[512] = { 0 };

			int waited;
			uint64_t gs = 0, ge = 0, seen;

			/* (2026-12-22) metal_gpu_times=1: the wait that also asks the kernel when the GPU began and
			 * ended it */
			if (alioth_w11.gpu_times && mesa.fence_wait_times != NULL) {
				waited = mesa.fence_wait_times(device, fence, why, sizeof(why), _submitMark, &gs, &ge);
			} else {
				waited = alioth_fence_wait(device, fence, why, sizeof(why));
			}
			seen = mach_absolute_time();
			if (waited == 0 && ge > gs && gs != 0) {
				alioth_gpu_times_mach(gs, ge, seen, &_gpuOwnStart, &_gpuOwnEnd);
			}
			complete(waited, why, seen);
		});
		return;
	}
	if (([completed count] > 0 || [signals count] > 0) && _status != RW_CB_ERROR) {
		/* the same promise, kept here where the library cannot split the wait */
		[self waitUntilCompleted];
	}
	if (_status == RW_CB_ERROR) {
		[self aliothMirrorsBack:NO];    /* (12-09, metal_nocopy=1: what it may have written, let go of) */
	}
	/* (the K40's, 11-16) visibility results: query_result waits for its own work here */
	[self aliothQueriesBack:_status != RW_CB_ERROR];
	/* (the K40's) the events, after the wait as above -- or at once for a buffer that failed, so that no waiter is
	 * left with a value nothing will set */
	for (AliothMetalSignal *s in signals) {
		[s->event aliothSignal:s->value];
	}
	[signals release];
	for (id handler in completed) {
		[self aliothDeliver:(void (^)(id))handler];
	}
	[completed release];
}

/* -commitWithDeadline: is an abstract entry of _MTLCommandBuffer, so inheriting it aborts
 * rather than defaulting. The deadline is for work that is worthless if it is late (a frame
 * that misses its vsync); Apple's drivers hand it to the GPU's scheduler. There is one
 * scheduler here and one priority, so the deadline cannot be honoured -- but the COMMIT
 * must happen, and a deadline that is merely unmet is a late frame while a commit that
 * never happens is a daemon waiting for ever. */
- (void)commitWithDeadline:(NSUInteger)deadline
{
	(void)deadline;
	RW_ONCE("a command buffer was committed with a deadline; this driver "
		"has one ring and no scheduler to tell, so the work is committed and the "
		"deadline is not promised\n");
	[self commit];
}

- (void)addPurgedResource:(id)resource { (void)resource; [self aliothPurgedNote]; }
- (void)addPurgedHeap:(id)heap         { (void)heap; [self aliothPurgedNote]; }

/* Metal records on a command buffer every resource of its that was purged while the buffer
 * referenced it, so that -commit can fail the buffer instead of reading pages that are
 * gone. Nothing of this driver's is ever volatile -- -setPurgeableState: answers
 * MTLPurgeableStateNonVolatile for every resource, which is what they are -- so a report
 * here means Metal and this driver disagree about a resource, and that is worth a line
 * rather than a silent buffer that fails later for no stated reason. */
- (void)aliothPurgedNote
{
	RW_ONCE("Metal reported a purged resource on a command buffer, but "
		"nothing this driver allocates is volatile; the report is noted and the "
		"buffer is not failed\n");
}


@end

/*
 * (the K40's, 12-09) What an encoder is given to bind -- a depth/stencil state, a sampler, a buffer, a texture -- KEPT
 * by the encoder until another takes its slot or the encoder goes, as the pipeline state already was and as Metal's
 * own encoders keep what they are given. An application under ARC that makes the object in the call that binds it,
 * `[e setDepthStencilState:[device newDepthStencilStateWithDescriptor:d]]`, has released it before its next draw; the
 * slot held the dead pointer, the draw recorded it, and the command buffer's run sent -mesaDepthStencil to whatever
 * the allocator had put there since: System Check 1.5's pix.draw.depth and pix.draw.stencil died of
 * "-[__NSArrayM mesaDepthStencil]: unrecognized selector". (The draw's work keeps them from there, as before.)
 */
static void
alioth_bind_slot(id *slot, id object)
{
	if (*slot != object) {
		[object retain];
		[*slot release];
		*slot = object;
	}
}

@implementation AliothMetalSplitZS

- (struct rwa_texture *)prepare:(char *)why size:(size_t)size
{
	if (invalid != NULL || mesa.split_zs_begin == NULL || mesa.split_zs_finish == NULL || prepareFailed) {
		snprintf(why, size, "%s", invalid != NULL ? invalid : prepareFailed ?
		    "separate depth/stencil preparation already failed" : "separate depth/stencil requires a matching libhakios.air");
		prepareFailed = YES;
		return NULL;
	}
	if (target == NULL) {
		target = mesa.split_zs_begin([depth mesaTexture], [stencil mesaTexture], load, why, size);
		prepareFailed = target == NULL;
	}
	return target;
}

- (BOOL)finish:(char *)why size:(size_t)size
{
	BOOL resolveZ = depthStore == MTLStoreActionMultisampleResolve || depthStore == MTLStoreActionStoreAndMultisampleResolve;
	BOOL resolveS = stencilStore == MTLStoreActionMultisampleResolve || stencilStore == MTLStoreActionStoreAndMultisampleResolve;
	unsigned store = ((depthStore == MTLStoreActionStore || depthStore == MTLStoreActionStoreAndMultisampleResolve)
	    ? RWA_SPLIT_ZS_DEPTH : 0) | ((stencilStore == MTLStoreActionStore || stencilStore == MTLStoreActionStoreAndMultisampleResolve)
	    ? RWA_SPLIT_ZS_STENCIL : 0);

	if (prepareFailed) {
		snprintf(why, size, "separate depth/stencil preparation failed before store");
		return NO;
	}
	if (invalid != NULL || depthStore > MTLStoreActionStoreAndMultisampleResolve ||
	    stencilStore > MTLStoreActionStoreAndMultisampleResolve ||
	    (resolveZ && (depthResolve == nil || depthResolveFilter != MTLMultisampleDepthResolveFilterSample0)) ||
	    (resolveS && (stencilResolve == nil || stencilResolveFilter != MTLMultisampleStencilResolveFilterSample0))) {
		snprintf(why, size, "%s", invalid != NULL ? invalid :
		    "separate depth/stencil store requires a known action and a destination using sample-zero resolve");
		return NO;
	}
	if (target == NULL && !resolveZ && !resolveS) {
		return YES;
	}
	if (mesa.split_zs_finish == NULL) {
		snprintf(why, size, "separate depth/stencil requires a matching libhakios.air");
		return NO;
	}
	struct rwa_texture *rz = resolveZ ? [depthResolve mesaTexture] : NULL;
	struct rwa_texture *rs = resolveS ? [stencilResolve mesaTexture] : NULL;
	if ((resolveZ && rz == NULL) || (resolveS && rs == NULL)) {
		snprintf(why, size, "the compiler library could not provide a separate depth/stencil resolve destination");
		return NO;
	}
	int rc = mesa.split_zs_finish(target, [depth mesaTexture], [stencil mesaTexture], store, rz, rs, why, size);
	if (target != NULL) {
		mesa.texture_destroy(target);
		target = NULL;
	}
	return rc == 0;
}

- (void)dealloc
{
	if (target != NULL) {
		mesa.texture_destroy(target);
	}
	[depth release];
	[stencil release];
	[depthResolve release];
	[stencilResolve release];
	[super dealloc];
}

@end

@implementation AliothMetalRenderEncoder {
	AliothMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder */
	id _recorder;                               /* (the K40's) -aliothSetRecorder:; _commandBuffer by default */
	AliothMetalRenderPipeline *_pipeline;
	id _color[8];
	id _resolve[8];         /* (the K40's) each colour attachment's resolveTexture, resolved at -endEncoding */
	/* (2027-01-01) the resolve textures of attachments whose store action the descriptor leaves open
	 * (MTLStoreActionUnknown): taken for _resolve and _depthResolve when the action given later is a resolve */
	id _resolveLate[8], _depthResolveLate;
	/* (the K40's, 11-16) attachments resolved in the tiles: _color[i] is then the resolve texture, _msaa[i] the
	 * multisample one the pass named (used only if the pass draws nothing: -endEncoding) */
	id _msaa[8];
	unsigned _tileMask, _tileSamples;
	unsigned _proxyMask;    /* (11-16) of those, resolved into a proxy that the resolve blit copies into _resolve[i] */
	unsigned _renderWidth, _renderHeight;   /* (12-12, S2.1) the descriptor's renderTargetWidth / Height, 0: none */
	NSUInteger _areaWidth, _areaHeight;     /* (12-12, S2.1) metal_mixed_sizes=1: the area drawn over (alioth_pass_mixed) */
	/* (the K40's, 11-16) the pass's visibilityResultBuffer, the mode and offset set last, the pass's number */
	id _visibility;
	NSUInteger _visMode, _visOffset;
	BOOL _visUsed;
	unsigned _pass;
	unsigned _colorCount;
	float _clearColor[4];
	BOOL _clears;
	/* (the K40's, 11-16) each colour attachment's own clear colour, and which of them clear (bit i: attachment i);
	 * _clearColor/_clears are the first cleared one's, for a library without RWA_DRAW_CLEAR_EACH */
	float _clearColors[8][4];
	unsigned _clearMask;
	/* (the K40's, 11-16) MTLDepthClipModeClamp; and the depth attachment's store action (-setDepthStoreAction: may
	 * set it after the descriptor's), DontCare letting the GPU skip writing it out at the pass's end */
	BOOL _depthClamp;
	NSUInteger _depthStore, _stencilStore;
	BOOL _depthNamed, _stencilNamed;
	id _depth;
	AliothMetalSplitZS *_splitZS;
	id _depthResolve;
	id _depthStencilState;
	float _clearDepth;
	unsigned _clearStencil;
	BOOL _clearsDepth, _clearsStencil;
	unsigned _stencilReference[2];
	float _depthRange[2];
	BOOL _hasDepthRange;
	float _viewport[4];
	BOOL _hasViewport;
	unsigned _cullMode, _frontCCW, _fillLines;      /* (the K40's) -setCullMode: and its kin */
	unsigned _scissor[4];
	BOOL _hasScissor;
	float _blendColor[4];                           /* (the K40's) blend colour, depth bias */
	float _depthBias[3];
	id _pendingIndirect;                            /* (the K40's) the indirect draw being recorded */
	NSUInteger _pendingIndirectOffset;
	id _vertexBuffers[RW_MAX_BUFFERS];
	NSUInteger _vertexBufferOffsets[RW_MAX_BUFFERS];
	id _fragmentBuffers[RW_MAX_BUFFERS];
	NSUInteger _fragmentBufferOffsets[RW_MAX_BUFFERS];
	id _fragmentTextures[RW_MAX_BUFFERS];
	id _fragmentSamplers[RW_MAX_BUFFERS];
	unsigned _vertexBufferCount, _fragmentBufferCount;
	unsigned _fragmentTextureCount, _fragmentSamplerCount;
	id _vertexTextures[RW_MAX_BUFFERS];             /* (the K40's) the vertex stage's, as the fragment's */
	id _vertexSamplers[RW_MAX_BUFFERS];
	unsigned _vertexTextureCount, _vertexSamplerCount;
	BOOL _complained;
	BOOL _drew, _ended;     /* (the K40's: a draw was recorded; -endEncoding has run) */
	unsigned _tracePass, _traceDraws;       /* (2026-12-23, metal_draw_trace=N) its number in a frame; draws */
}

/* (the K40's) The texture a pass draws into for an attachment's texture, level, slice and depthPlane:
 * a view of that level and slice (-aliothAttachmentLevel:slice:), or the texture itself when it is all
 * of a 2D one. A 3D texture's plane is not served (the library refuses a 3D attachment by name). */
static id
alioth_attachment_texture(id texture, NSUInteger level, NSUInteger slice, NSUInteger plane)
{
	id view;

	if (texture == nil || ![texture isKindOfClass:[AliothMetalTexture class]]) {
		return texture;
	}
	if (plane != 0) {
		RW_ONCE("a pass into depth plane %lu of a 3D texture: not served here\n", (unsigned long)plane);
		return texture;
	}
	view = [(AliothMetalTexture *)texture aliothAttachmentLevel:level slice:slice];
	return view != nil ? view : texture;
}

/* A separate attachment must never fall back to level/slice zero on an invalid view. */
static id
alioth_split_view(id texture, NSUInteger level, NSUInteger slice, NSUInteger plane)
{
	if (plane != 0 || level > UINT32_MAX || slice > UINT32_MAX || ![texture isKindOfClass:[AliothMetalTexture class]]) {
		return nil;
	}
	return [texture aliothAttachmentLevel:level slice:slice];
}

static AliothMetalSplitZS *
alioth_new_split_zs(MTLRenderPassDescriptor *descriptor)
{
	MTLRenderPassDepthAttachmentDescriptor *z = descriptor.depthAttachment;
	MTLRenderPassStencilAttachmentDescriptor *s = descriptor.stencilAttachment;
	if (!alioth_split_zs_on()) {
		return nil;     /* (issue #19) metal_split_zs=0: the encoder's old refusal */
	}
	if (z.texture == nil || s.texture == nil || (z.texture == s.texture && z.level == s.level &&
	    z.slice == s.slice && z.depthPlane == s.depthPlane)) {
		return nil;
	}
	AliothMetalSplitZS *pair = [[AliothMetalSplitZS alloc] init];
	if (z.resolveTexture != nil && [z.texture isKindOfClass:[AliothMetalTexture class]]) {
		[(AliothMetalTexture *)z.texture aliothNoTileOnly];
	}
	if (s.resolveTexture != nil && [s.texture isKindOfClass:[AliothMetalTexture class]]) {
		[(AliothMetalTexture *)s.texture aliothNoTileOnly];
	}
	pair->depth = [alioth_split_view(z.texture, z.level, z.slice, z.depthPlane) retain];
	pair->stencil = [alioth_split_view(s.texture, s.level, s.slice, s.depthPlane) retain];
	pair->depthResolve = [alioth_split_view(z.resolveTexture, z.resolveLevel, z.resolveSlice, z.resolveDepthPlane) retain];
	pair->stencilResolve = [alioth_split_view(s.resolveTexture, s.resolveLevel, s.resolveSlice, s.resolveDepthPlane) retain];
	pair->depthResolveFilter = z.depthResolveFilter;
	pair->stencilResolveFilter = s.stencilResolveFilter;
	pair->load = (z.loadAction == MTLLoadActionLoad ? RWA_SPLIT_ZS_DEPTH : 0) |
	    (s.loadAction == MTLLoadActionLoad ? RWA_SPLIT_ZS_STENCIL : 0);
	if (pair->depth == nil || pair->stencil == nil) {
		pair->invalid = "invalid level, slice or texture for a separate depth/stencil attachment";
	} else if (z.loadAction > MTLLoadActionClear || s.loadAction > MTLLoadActionClear) {
		pair->invalid = "invalid load action for a separate depth/stencil attachment";
	}
	return pair;
}

static void
alioth_record_split_finish(AliothMetalCommandBuffer *buffer, AliothMetalSplitZS *pair, NSUInteger depth, NSUInteger stencil)
{
	pair->depthStore = depth;
	pair->stencilStore = stencil;
	[buffer recordBlit:pair];
}

/* (2026-12-12, S2.1) metal_mixed_sizes=1: a pass whose attachments differ in size, or whose renderTargetWidth / Height
 * is smaller than they are, said -- the area the library draws it over (air_metal.c rwa_device.mixed_sizes: the
 * smallest attachment, then the render target's size when given and smaller) and every attachment's size. The first,
 * then every power of two (RW_AGAIN). That area into *area_w x *area_h, said or not (0 x 0: no attachment). */
static void
alioth_pass_mixed(const id *color, unsigned count, id depth, unsigned rw, unsigned rh, NSUInteger *area_w,
    NSUInteger *area_h)
{
	char sizes[320] = "";
	size_t used = 0;
	NSUInteger w = 0, h = 0, bw = 0, bh = 0;
	BOOL differ = NO, any = NO;

	for (unsigned i = 0; i <= count; i++) {
		id<MTLTexture> t = i < count ? color[i] : depth;

		if (t == nil || ![t respondsToSelector:@selector(width)]) {
			continue;
		}
		NSUInteger tw = [t width], th = MAX([t height], (NSUInteger)1);

		if (any && (tw != bw || th != bh)) {
			differ = YES;
		}
		if (!any) {
			bw = tw;
			bh = th;
			w = tw;
			h = th;
		}
		any = YES;
		w = MIN(w, tw);
		h = MIN(h, th);
		if (used < sizeof(sizes)) {
			int n = i < count ? snprintf(sizes + used, sizeof(sizes) - used, "%scolour %u %lux%lu", used ? ", " : "",
			    i, (unsigned long)tw, (unsigned long)th) : snprintf(sizes + used, sizeof(sizes) - used,
			    "%sdepth %lux%lu", used ? ", " : "", (unsigned long)tw, (unsigned long)th);

			used += n > 0 ? (size_t)n : 0;
		}
	}
	BOOL smaller = any && ((rw != 0 && rw < w) || (rh != 0 && rh < h));

	if (rw != 0 && rw < w) {
		w = rw;
	}
	if (rh != 0 && rh < h) {
		h = rh;
	}
	*area_w = w;
	*area_h = h;
	if (!differ && !smaller) {
		return;
	}
	RW_AGAIN("metal_mixed_sizes=1: a pass %s is drawn over %lux%lu (%s; renderTarget %ux%u)\n",
	    differ ? "whose attachments differ in size" : "whose renderTargetWidth/Height is smaller than its attachments",
	    (unsigned long)w, (unsigned long)h, sizes, rw, rh);
}

/*
 * (the K40's, 11-16) MULTISAMPLE RESOLVED IN THE TILES. A pass whose multisample colour attachment ends in
 * MTLStoreActionMultisampleResolve -- the samples not wanted after it -- and does not load them: the draws render into
 * the one-sample resolve texture through a surface of the pass's sample count, so the GPU keeps the samples in its
 * tile memory and averages them into the resolve texture as each tile is written out (rwa_draw.tile_resolve_mask;
 * freedreno a6xx's resolve at the tile store, EXT_multisampled_render_to_texture's road). Until now the samples went
 * out to memory whole and a blit read them back: at 1125x2436 RGBA16Float x4 (System Check's metal.engine.screen)
 * ~88 MB written and read again every frame, then a flush of its own. Metal's own tile GPUs do the same with
 * memoryless multisample textures. Not for: a load (the samples are read), StoreAndMultisampleResolve (they are
 * kept), a resolve texture of another format or size or without MTLTextureUsageRenderTarget, a parallel pass
 * (its later sub-encoders load the earlier ones' samples -- the parallel encoder asks to store them), 3D planes.
 * Boot-arg metal_tile_resolve=0: the old road.
 */
enum { ALIOTH_TILE_NO, ALIOTH_TILE_DIRECT, ALIOTH_TILE_PROXY };

/*
 * (2026-12-22, boot-arg metal_tile_unresolve=1; Yamanote Rush's strips at scene start, plan "finish Metal" step 1)
 * A pass resolved in the tiles never writes its multisample texture: the samples stay what they were. Unity's URP then
 * LOADS that texture in its next pass (the transparents: load 1, store MultisampleResolve -- a resolve by a blit) and
 * the blit puts the stale samples plus the new draws over the right picture: garbage at a scene's start (horizontal
 * strips), the previous frame afterwards. Boot-arg metal_tile_resolve=0 (every resolve through memory) took the strips
 * away (arm F, 22:4x). With this switch a texture resolved in the tiles remembers its resolve texture
 * (-aliothSamplesIn), and a later pass that loads it first copies that picture back into every sample (the resolve
 * blit the other way: Gallium's blit of one sample into many writes them all), then goes on as before.
 *
 * (2026-12-23, DEFAULT ON; metal_tile_unresolve=0 goes back) Yamanote Rush in rain (Today's run): its opaque pass (4x
 * RG11B10Float, store MultisampleResolve) is resolved in the tiles, and the sky pass and the rain pass after it LOAD the
 * samples; the rain pass ADDS the wet-ground reflection (blend One/One). The stale samples carried the previous frame's
 * reflection, so it added up frame after frame to inf/NaN: black blots with white bloom edges, and a white haze where
 * the cab, the tracks and the platform should be. With this switch (phone, run 202104) the scene is right in rain.
 * Metal leaves the samples undefined after a resolve-only store, but Unity on this device loads them as an
 * immediate-mode GPU keeps them; this driver's own rule is that colour attachments are always stored. System Check
 * metal.msaa.reload.
 */
static BOOL
alioth_tile_unresolve_on(void)
{
	static dispatch_once_t once;
	static BOOL on = YES;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 &&
		    strstr(args, "metal_tile_unresolve=0") != NULL) {
			on = NO;
			rw_print("metal_tile_unresolve=0: a pass that loads a multisample texture resolved in the tiles "
			    "before starts from its stale samples (as before 2026-12-23)\n");
		}
	});
	return on;
}

static int
alioth_tile_resolve_fits(MTLRenderPassColorAttachmentDescriptor *attachment)
{
	static dispatch_once_t once;
	static BOOL off, iosurfaces = YES, proxies;
	id texture = [attachment texture], resolve = [attachment resolveTexture];
	NSUInteger level = [attachment level], resolveLevel = [attachment resolveLevel];

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t len = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0) {
			off = strstr(args, "metal_tile_resolve=0") != NULL;
			/* (11-17: straight into IOSurfaces is the default again; 4 = the old road for them as 83f0925 had it,
			 * 3 = into a proxy then a blit as 78b7ef9 did -- a test road) */
			proxies = strstr(args, "metal_tile_resolve=3") != NULL;
			iosurfaces = strstr(args, "metal_tile_resolve=4") == NULL && !proxies;
		}
		if (off || !iosurfaces) {
			rw_print("metal_tile_resolve=%d: multisample resolves %s\n", off ? 0 : proxies ? 3 : 4, off ? "go through "
			    "memory and a blit" : proxies ? "in the tiles into a proxy for an IOSurface, then a blit (a test road)" :
			    "in the tiles, but into IOSurfaces through memory and a blit");
		}
	});
	if (off || mesa.draw_features == NULL || !(mesa.draw_features() & RWA_DRAW_TILE_RESOLVE) ||
	    [attachment storeAction] != MTLStoreActionMultisampleResolve || [attachment loadAction] == MTLLoadActionLoad ||
	    ![texture isKindOfClass:[AliothMetalTexture class]] || ![resolve isKindOfClass:[AliothMetalTexture class]] ||
	    [attachment depthPlane] != 0 || [attachment resolveDepthPlane] != 0) {
		return ALIOTH_TILE_NO;
	}
	if (!([texture sampleCount] > 1 && [resolve sampleCount] == 1 && [texture pixelFormat] == [resolve pixelFormat] &&
	    ([resolve usage] & MTLTextureUsageRenderTarget) != 0 &&
	    MAX([texture width] >> level, 1u) == MAX([resolve width] >> resolveLevel, 1u) &&
	    MAX([texture height] >> level, 1u) == MAX([resolve height] >> resolveLevel, 1u))) {
		return ALIOTH_TILE_NO;
	}
	/*
	 * (11-17) INTO AN IOSURFACE TOO, AGAIN. On 11-16 Flutter's on-screen pass resolved in the tiles into its drawable
	 * came out empty, and IOSurfaces were kept on the old road (83f0925). The cause was not the IOSurface: freedreno's
	 * hardware binning read Impeller's vertex positions from the wrong register (its vertex stages put the position
	 * last; fixed in the compiler library, 4d0fde0), and a pass resolved in the tiles is always binned. Since the fix
	 * (round b34): Flutter drawn, its frame test 91-100 a second against 74 on the old road, its GPU time a command
	 * buffer 4.5-6.1 ms against 9.6. metal_tile_resolve=4: IOSurfaces through memory and a blit as before; =3: a proxy.
	 */
	if ([(AliothMetalTexture *)resolve aliothImported]) {
		return iosurfaces ? ALIOTH_TILE_DIRECT : proxies ? ALIOTH_TILE_PROXY : ALIOTH_TILE_NO;
	}
	return ALIOTH_TILE_DIRECT;
}

- (instancetype)initWithAliothCommandBuffer:(AliothMetalCommandBuffer *)commandBuffer
				  descriptor:(MTLRenderPassDescriptor *)descriptor splitZS:(AliothMetalSplitZS *)splitZS
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	_recorder = commandBuffer;
	_visibility = [descriptor visibilityResultBuffer];
	_pass = [commandBuffer aliothNextPass];

	/* What the pass is drawing into, and whether it begins by clearing. Metal keeps this in
	 * the pass descriptor rather than in the pipeline, so it belongs to the encoder. */
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *attachment =
		    [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		id texture = attachment != nil ? [attachment texture] : nil;

		if (texture == nil) {
			continue;
		}
		texture = alioth_attachment_texture(texture, [attachment level], [attachment slice],
						    [attachment depthPlane]);
		_color[i] = texture;
		_colorCount = i + 1;
		/*
		 * A resolve. The compiler library makes multisample attachments and renders
		 * into them (docs/metal.md 10.34), and the one-sample texture an application
		 * means to READ is the resolveTexture. (The K40, 2026-11-09: this driver
		 * resolved nothing and said so; now -endEncoding records the resolve after the
		 * pass's work, and the GPU does it at -commit, rwa_texture_resolve.) A resolve
		 * store action with no resolve texture is Metal's validation error; it is said
		 * and the attachment is stored.
		 */
		NSUInteger store = [attachment storeAction];
		/* (2026-12-22, metal_tile_unresolve=1) a multisample texture whose newest picture is in its
		 * resolve texture (its last pass was resolved in the tiles): taken here, and the mark cleared --
		 * this pass writes the samples, or (resolved in the tiles again, below) marks them anew. The
		 * copy back is after the resolve decision: a pass resolved in the tiles loads from the resolve
		 * texture and needs none. */
		id samplesOf = [attachment texture];
		BOOL unresolve = alioth_tile_unresolve_on() &&
		    [samplesOf isKindOfClass:[AliothMetalTexture class]] && [samplesOf sampleCount] > 1;
		id newest = nil;

		if (unresolve) {
			newest = [[(AliothMetalTexture *)samplesOf aliothSamplesIn] retain];
			[(AliothMetalTexture *)samplesOf aliothSetSamplesIn:nil];
		}

		if (store == MTLStoreActionMultisampleResolve ||
		    store == MTLStoreActionStoreAndMultisampleResolve) {
			if ([attachment resolveTexture] != nil) {
				_resolve[i] = alioth_attachment_texture([attachment resolveTexture],
				    [attachment resolveLevel], [attachment resolveSlice],
				    [attachment resolveDepthPlane]);
				int road = alioth_tile_resolve_fits(attachment);
				id proxy = road == ALIOTH_TILE_PROXY ?
				    [(AliothMetalDevice *)[commandBuffer device] aliothTileProxyLike:_resolve[i]] : nil;

				if (road == ALIOTH_TILE_DIRECT) {
					/* resolved in the tiles: the draws render into the resolve texture at the pass's
					 * sample count, and no resolve blit follows (alioth_tile_resolve_fits says why) */
					_msaa[i] = texture;
					_color[i] = _resolve[i];
					_resolve[i] = nil;
					_tileMask |= 1u << i;
					_tileSamples = (unsigned)[[attachment texture] sampleCount];
				} else if (proxy != nil) {
					/* resolved in the tiles into the proxy, which the resolve blit at -endEncoding copies
					 * into the drawable (_resolve[i] stays it) */
					_msaa[i] = texture;
					_color[i] = proxy;
					_tileMask |= 1u << i;
					_proxyMask |= 1u << i;
					_tileSamples = (unsigned)[[attachment texture] sampleCount];
				}
				/* (2026-12-22, metal_tile_unresolve=1) resolved in the tiles: its samples are not
				 * written, its newest picture is the resolve texture's (level and slice 0 only:
				 * what the copy back takes) */
				if (unresolve && (_tileMask & (1u << i)) != 0 && [attachment resolveLevel] == 0 &&
				    [attachment resolveSlice] == 0 && [attachment level] == 0 &&
				    [attachment slice] == 0) {
					[(AliothMetalTexture *)samplesOf
					    aliothSetSamplesIn:[attachment resolveTexture]];
				}
			} else {
				rw_print("colour attachment %u asks for a multisample resolve "
				         "(storeAction %lu) with no resolveTexture; the attachment is "
				         "stored and nothing is resolved\n", i, (unsigned long)store);
			}
		} else if (store == MTLStoreActionUnknown && [attachment resolveTexture] != nil) {
			_resolveLate[i] = alioth_attachment_texture([attachment resolveTexture],
			    [attachment resolveLevel], [attachment resolveSlice], [attachment resolveDepthPlane]);
		}
		/* (2026-12-22, metal_tile_unresolve=1) this pass draws into the samples and LOADS them, and their
		 * newest picture is the resolve texture's: copied back into every sample first (Gallium's blit of
		 * one sample into many writes them all), recorded ahead of the pass's first draw
		 * (alioth_tile_unresolve_on says why) */
		if (newest != nil) {
			if ((_tileMask & (1u << i)) == 0 && [attachment loadAction] == MTLLoadActionLoad &&
			    [attachment level] == 0 && [attachment slice] == 0 && [attachment depthPlane] == 0) {
				AliothMetalBlit *b = [[AliothMetalBlit alloc] init];

				b->kind = ALIOTH_BLIT_RESOLVE;  /* (rwa_texture_resolve: one sample into many) */
				b->source = [newest retain];
				b->destination = [samplesOf retain];
				[_recorder recordBlit:b];
				[b release];
				RW_ONCE("metal_tile_unresolve=1: a %lux%lu multisample texture loaded after a pass "
				    "resolved it in the tiles: its resolve texture copied back into its samples\n",
				    (unsigned long)[samplesOf width], (unsigned long)[samplesOf height]);
			}
			[newest release];
		}
		/* (the K40's, 11-16) every attachment's own load action and colour: only attachment 0's was read, and
		 * the library cleared EVERY colour attachment with it -- a G-buffer's normals cleared to the albedo's
		 * colour, an attachment that loads cleared anyway */
		if ([attachment loadAction] == MTLLoadActionClear) {
			MTLClearColor c = [attachment clearColor];

			_clearColors[i][0] = (float)c.red;
			_clearColors[i][1] = (float)c.green;
			_clearColors[i][2] = (float)c.blue;
			_clearColors[i][3] = (float)c.alpha;
			if (_clearMask == 0) {
				memcpy(_clearColor, _clearColors[i], sizeof(_clearColor));
			}
			_clearMask |= 1u << i;
			_clears = YES;
		}
	}
	MTLRenderPassDepthAttachmentDescriptor *za = [descriptor depthAttachment];
	MTLRenderPassStencilAttachmentDescriptor *sa = [descriptor stencilAttachment];
	id ztex = [za texture];
	id stex = [sa texture];

	_splitZS = splitZS != nil ? [splitZS retain] : alioth_new_split_zs(descriptor);
	if (_splitZS == nil && ztex != nil && stex != nil && ztex != stex) {
		/* (issue #19) metal_split_zs=0: two textures, refused out loud as before 2026-12-26 -- a Gallium
		 * framebuffer has one zsbuf, and quietly taking the depth one would drop the stencil half */
		rw_print("the depth attachment and the stencil attachment are two "
		         "different textures; one texture carries both aspects here, so this "
		         "pass is encoded with neither (metal_split_zs=0; without it they are drawn through one combined target)\n");
	} else {
		if (_splitZS != nil) {
			_depth = _splitZS->depth;
		} else {
			MTLRenderPassAttachmentDescriptor *zd = ztex != nil ? (MTLRenderPassAttachmentDescriptor *)za : sa;

			_depth = alioth_attachment_texture(ztex != nil ? ztex : stex, [zd level], [zd slice], [zd depthPlane]);
			/* A combined or depth-only resolve still uses the existing path. */
			if (ztex != nil && [za resolveTexture] != nil &&
			    ([za storeAction] == MTLStoreActionMultisampleResolve ||
			     [za storeAction] == MTLStoreActionStoreAndMultisampleResolve ||
			     [za storeAction] == MTLStoreActionUnknown)) {
				id to = alioth_attachment_texture([za resolveTexture], [za resolveLevel],
				    [za resolveSlice], [za resolveDepthPlane]);

				if ([za storeAction] == MTLStoreActionUnknown) {
					_depthResolveLate = to;
				} else {
					_depthResolve = to;
				}
				if ([ztex respondsToSelector:@selector(aliothNoTileOnly)]) {
					[ztex aliothNoTileOnly];
				}
				if ([za depthResolveFilter] != MTLMultisampleDepthResolveFilterSample0) {
					RW_ONCE("a depth resolve asks for the minimum or maximum of the samples; "
						"this driver resolves depth to sample 0\n");
				}
			}
		}
		if (ztex != nil && [za loadAction] == MTLLoadActionClear) {
			_clearDepth = (float)[za clearDepth];
			_clearsDepth = YES;
		}
		if (stex != nil && [sa loadAction] == MTLLoadActionClear) {
			_clearStencil = (unsigned)[sa clearStencil];
			_clearsStencil = YES;
		}
		_depthStore = ztex != nil ? [za storeAction] : MTLStoreActionDontCare;
		_stencilStore = stex != nil ? [sa storeAction] : MTLStoreActionDontCare;
		_depthNamed = ztex != nil;
		_stencilNamed = stex != nil;
	}
	/* (2026-12-12, S2.1) the render target's size when the pass names one (0, Metal's default: the attachments'),
	 * for the library's metal_mixed_sizes=1 (rwa_draw.render_width / render_height); that pass said when its
	 * attachments differ in size */
	if ([descriptor respondsToSelector:@selector(renderTargetWidth)] &&
	    [descriptor respondsToSelector:@selector(renderTargetHeight)]) {
		_renderWidth = (unsigned)MIN([descriptor renderTargetWidth], (NSUInteger)UINT32_MAX);
		_renderHeight = (unsigned)MIN([descriptor renderTargetHeight], (NSUInteger)UINT32_MAX);
	}
	if (alioth_mixed_sizes) {
		alioth_pass_mixed(_color, _colorCount, _depth, _renderWidth, _renderHeight, &_areaWidth, &_areaHeight);
	}
	alioth_pass_census(descriptor, _tileMask);
	/* (2026-12-23, metal_draw_trace=N) the pass's line, while a frame is said */
	if (__builtin_expect(alioth_trace_live, 0)) {
		[self aliothTracePass:descriptor];
	}
	return self;
}

/* (2026-12-23, metal_draw_trace=N) the pass's and the draw's trace lines below are built in `line` with this */
#define TRACE_ADD(...) alioth_census_add(line, sizeof(line), &used, __VA_ARGS__)

/* (2026-12-23, metal_draw_trace=N) this pass's line: its attachments as the descriptor names them (the textures the
 * application made, not the views and resolve targets this encoder draws into, so they match its draws' textures) */
- (void)aliothTracePass:(MTLRenderPassDescriptor *)descriptor
{
	char line[2000];
	size_t used = 0;

	_tracePass = __atomic_add_fetch(&alioth_trace.passes, 1, __ATOMIC_RELAXED);
	TRACE_ADD("pass %u (command buffer #%06x, its pass %u):", _tracePass, alioth_trace_id(_commandBuffer), _pass);
	for (unsigned i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *a = [[descriptor colorAttachments] objectAtIndexedSubscript:i];
		id t = [a texture];

		if (t == nil) {
			continue;
		}
		TRACE_ADD(" colour %u ", i);
		alioth_trace_texture(line, sizeof(line), &used, t);
		TRACE_ADD(" load %lu store %lu", (unsigned long)[a loadAction], (unsigned long)[a storeAction]);
		if ([a loadAction] == MTLLoadActionClear) {
			MTLClearColor c = [a clearColor];

			TRACE_ADD(" clear %g,%g,%g,%g", c.red, c.green, c.blue, c.alpha);
		}
		if ([a level] != 0 || [a slice] != 0) {
			TRACE_ADD(" level %lu slice %lu", (unsigned long)[a level], (unsigned long)[a slice]);
		}
		if ([a resolveTexture] != nil) {
			TRACE_ADD(" -> resolve ");
			alioth_trace_texture(line, sizeof(line), &used, [a resolveTexture]);
			TRACE_ADD("%s", (_tileMask & (1u << i)) != 0 ? " in the tiles" : " by a blit");
		}
		TRACE_ADD(";");
	}
	MTLRenderPassDepthAttachmentDescriptor *za = [descriptor depthAttachment];
	MTLRenderPassStencilAttachmentDescriptor *sa = [descriptor stencilAttachment];
	id z = [za texture], s = [sa texture];

	if (z != nil || s != nil) {
		TRACE_ADD(" depth/stencil ");
		alioth_trace_texture(line, sizeof(line), &used, z != nil ? z : s);
	} else {
		TRACE_ADD(" no depth/stencil;");
	}
	if (z != nil) {
		TRACE_ADD(", depth load %lu store %lu", (unsigned long)[za loadAction],
		    (unsigned long)[za storeAction]);
		if ([za loadAction] == MTLLoadActionClear) {
			TRACE_ADD(" clear %g", [za clearDepth]);
		}
		if ([za resolveTexture] != nil) {
			TRACE_ADD(" -> resolve ");
			alioth_trace_texture(line, sizeof(line), &used, [za resolveTexture]);
		}
	}
	if (s != nil) {
		TRACE_ADD(", stencil load %lu store %lu", (unsigned long)[sa loadAction],
		    (unsigned long)[sa storeAction]);
		if ([sa loadAction] == MTLLoadActionClear) {
			TRACE_ADD(" clear %u", (unsigned)[sa clearStencil]);
		}
		if (z != nil && s != z) {
			TRACE_ADD(" (its own texture ");
			alioth_trace_texture(line, sizeof(line), &used, s);
			TRACE_ADD(")");
		}
	}
	if (z != nil || s != nil) {
		TRACE_ADD(";");
	}
	if (_renderWidth != 0 || _renderHeight != 0) {
		TRACE_ADD(" render target %ux%u;", _renderWidth, _renderHeight);
	}
	if (_visibility != nil) {
		TRACE_ADD(" visibility buffer;");
	}
	alioth_trace_say(NO, "%s", line);
}

/* (2026-12-23, metal_draw_trace=N) this draw's line: everything it is drawn with (alioth_trace_setup says why) */
- (void)aliothTraceDraw:(NSUInteger)primitive
		  start:(NSUInteger)start
		  count:(NSUInteger)count
		  index:(id)indexBuffer
		   type:(NSUInteger)indexType
		 offset:(NSUInteger)indexOffset
		   base:(NSInteger)baseVertex
	      instances:(NSUInteger)instances
	   baseInstance:(NSUInteger)baseInstance
{
	char line[3000];
	size_t used = 0;
	const struct alioth_trace_pipe *p = [_pipeline respondsToSelector:@selector(aliothTrace)] ?
	    [_pipeline aliothTrace] : NULL;
	NSString *label = [_pipeline respondsToSelector:@selector(label)] ? [(id)_pipeline label] : nil;
	id ds = _depthStencilState;
	unsigned shown = 0;

	if (_tracePass == 0) {
		/* (a pass begun before the frame was: numbered now; its attachments were not said) */
		_tracePass = __atomic_add_fetch(&alioth_trace.passes, 1, __ATOMIC_RELAXED);
		alioth_trace_say(NO, "pass %u (command buffer #%06x, its pass %u): begun before the frame, its "
		    "attachments not said", _tracePass, alioth_trace_id(_commandBuffer), _pass);
	}
	_traceDraws++;
	__atomic_add_fetch(&alioth_trace.draws, 1, __ATOMIC_RELAXED);
	TRACE_ADD("%u.%u pipeline #%06x", _tracePass, _traceDraws, alioth_trace_id(_pipeline));
	if (label != nil) {
		TRACE_ADD(" \"%s\"", [label UTF8String]);
	}
	TRACE_ADD(" vs %s fs %s", p != NULL ? p->stage[0] : "?", p != NULL ? p->stage[1] : "?");
	if (p != NULL) {
		TRACE_ADD(" samples %u depth/stencil formats %u/%u", p->sample_count, p->depth_format,
		    p->stencil_format);
	}
	TRACE_ADD("; primitive %lu ", (unsigned long)primitive);
	if (indexBuffer != nil) {
		TRACE_ADD("indexed %s count %lu offset %lu base vertex %ld", indexType == MTLIndexTypeUInt32 ? "u32" :
		    "u16", (unsigned long)count, (unsigned long)indexOffset, (long)baseVertex);
	} else {
		TRACE_ADD("vertices %lu from %lu", (unsigned long)count, (unsigned long)start);
	}
	TRACE_ADD(" instances %lu from %lu", (unsigned long)instances, (unsigned long)baseInstance);
	if (_pendingIndirect != nil) {
		TRACE_ADD(" (indirect: its counts from buffer #%06x at %lu)", alioth_trace_id(_pendingIndirect),
		    (unsigned long)_pendingIndirectOffset);
	}
	TRACE_ADD("; cull %u front %s%s", _cullMode, _frontCCW ? "ccw" : "cw", _fillLines ? " lines" : "");
	if (ds != nil && [ds respondsToSelector:@selector(aliothSummary)]) {
		TRACE_ADD("; %s", [(id<AliothCensusState>)ds aliothSummary]);
	} else {
		TRACE_ADD("; no depth/stencil state (no test, no write)");
	}
	TRACE_ADD(", reference front %u back %u%s%s", _stencilReference[0], _stencilReference[1],
	    _depth == nil ? " (no depth/stencil attachment)" : "", _depthClamp ? ", depth clamp" : "");
	if (_depthBias[0] != 0.0f || _depthBias[1] != 0.0f) {
		TRACE_ADD(", depth bias %g slope %g clamp %g", _depthBias[0], _depthBias[1], _depthBias[2]);
	}
	for (unsigned i = 0; p != NULL && i < p->color_count; i++) {
		const struct rwa_color_blend *b = &p->blend[i];

		TRACE_ADD("; colour %u format %u ", i, p->color_format[i]);
		if (b->blending_enabled) {
			TRACE_ADD("blend rgb %u/%u op %u alpha %u/%u op %u", b->source_rgb_blend_factor,
			    b->destination_rgb_blend_factor, b->rgb_blend_operation, b->source_alpha_blend_factor,
			    b->destination_alpha_blend_factor, b->alpha_blend_operation);
		} else {
			TRACE_ADD("no blend");
		}
		TRACE_ADD(" mask %x", b->write_mask);
	}
	if (_blendColor[0] != 0.0f || _blendColor[1] != 0.0f || _blendColor[2] != 0.0f || _blendColor[3] != 0.0f) {
		TRACE_ADD("; blend colour %g,%g,%g,%g", _blendColor[0], _blendColor[1], _blendColor[2], _blendColor[3]);
	}
	/* (the scissor and viewport as given; this encoder sends one of the whole target as none) */
	if (_hasScissor || _scissor[2] != 0 || _scissor[3] != 0) {
		TRACE_ADD("; scissor %u,%u %ux%u%s", _scissor[0], _scissor[1], _scissor[2], _scissor[3],
		    _hasScissor ? "" : " (the whole target)");
	} else {
		TRACE_ADD("; no scissor");
	}
	if (_hasDepthRange) {
		TRACE_ADD("; viewport %g,%g %gx%g z %g..%g%s", _viewport[0], _viewport[1], _viewport[2], _viewport[3],
		    _depthRange[0], _depthRange[1], _hasViewport ? "" : " (the whole target)");
	} else {
		TRACE_ADD("; no viewport set");
	}
	TRACE_ADD("; fragment textures");
	for (unsigned i = 0; i < _fragmentTextureCount && i < RW_MAX_BUFFERS; i++) {
		if (_fragmentTextures[i] != nil) {
			TRACE_ADD(" [%u] ", i);
			alioth_trace_texture(line, sizeof(line), &used, _fragmentTextures[i]);
			shown++;
		}
	}
	TRACE_ADD("%s; samplers", shown == 0 ? " none" : "");
	shown = 0;
	for (unsigned i = 0; i < _fragmentSamplerCount && i < RW_MAX_BUFFERS; i++) {
		if (_fragmentSamplers[i] != nil) {
			alioth_trace_sampler(line, sizeof(line), &used, i, _fragmentSamplers[i]);
			shown++;
		}
	}
	if (shown == 0) {
		TRACE_ADD(" none");
	}
	shown = 0;
	for (unsigned i = 0; i < _vertexTextureCount && i < RW_MAX_BUFFERS; i++) {
		if (_vertexTextures[i] != nil) {
			TRACE_ADD("%s [%u] ", shown++ == 0 ? "; vertex textures" : "", i);
			alioth_trace_texture(line, sizeof(line), &used, _vertexTextures[i]);
		}
	}
	/* (2027-01-02) the vertex buffers: their size, where the draw begins in them, the bytes from one vertex to the next, the
	 * attributes taken from them (offset:MTLVertexFormat) and their MTLStorageMode (0 shared, 2 private); then the
	 * vertices themselves, of a draw of 3000 indices or more whose index buffer the processor may read */
	shown = 0;
	for (unsigned i = 0; p != NULL && i < RW_MAX_BUFFERS && i < RWA_MAX_VERTEX_BUFFERS; i++) {
		if (_vertexBuffers[i] == nil || p->layout[i].stride == 0) {
			continue;
		}
		TRACE_ADD("%s [%u] #%06x %lu from %lu each %u storage %lu:", shown++ == 0 ? "; vertex buffers" : "", i,
		    alioth_trace_id(_vertexBuffers[i]), (unsigned long)[(id<MTLBuffer>)_vertexBuffers[i] length],
		    (unsigned long)_vertexBufferOffsets[i], p->layout[i].stride,
		    (unsigned long)[(id<MTLBuffer>)_vertexBuffers[i] storageMode]);
		for (unsigned a = 0; a < RWA_MAX_VERTEX_ATTRIBUTES; a++) {
			if (p->attribute[a].format != 0 && p->attribute[a].buffer_index == i) {
				TRACE_ADD(" %u:%u", p->attribute[a].offset, p->attribute[a].format);
			}
		}
	}
	if (indexBuffer != nil && count >= 3000) {
		const uint8_t *from = [(id<MTLBuffer>)indexBuffer contents];
		bool wide = indexType == MTLIndexTypeUInt32;

		TRACE_ADD("; index storage %lu", (unsigned long)[(id<MTLBuffer>)indexBuffer storageMode]);
		if (from != NULL && indexOffset + count * (wide ? 4 : 2) <= [(id<MTLBuffer>)indexBuffer length]) {
			size_t different, run;

			alioth_trace_indices(from + indexOffset, wide, count, &different, &run);
			TRACE_ADD(", %lu different vertices, %lu run", (unsigned long)different, (unsigned long)run);
		}
	}
	alioth_trace_say(NO, "%s", line);
}
#undef TRACE_ADD

/* (2026-12-23, metal_draw_trace=N) the pass's end: its draws, its resolves by a blit, its final depth/stencil
 * stores */
- (void)aliothTracePassEnd
{
	unsigned blits = 0;

	for (unsigned i = 0; i <= _colorCount && i <= 8; i++) {
		id from = i < _colorCount ? _color[i] : _depth;
		id to = i < _colorCount ? _resolve[i] : _depthResolve;

		blits += from != nil && to != nil;
	}
	alioth_trace_say(NO, "pass %u ends: %u draws%s, %u resolves by a blit; depth store %lu, stencil store %lu%s",
	    _tracePass, _traceDraws, !_drew && (_clears || _clearsDepth || _clearsStencil) ? " (a clear only)" : "",
	    blits, (unsigned long)_depthStore, (unsigned long)_stencilStore,
	    _depth == nil ? " (no depth/stencil)" : "");
}

- (id)device { return [_commandBuffer device]; }

- (void)aliothSetRecorder:(id)recorder { _recorder = recorder != nil ? recorder : _commandBuffer; }

/* (the K40's) retained, as Metal's encoder does (the compute encoder says why) */
- (void)setRenderPipelineState:(id)state
{
	if (state != _pipeline) {
		[_pipeline release];
		_pipeline = [state retain];
	}
}

- (void)dealloc
{
	[_pipeline release];
	[_splitZS release];
	[_depthStencilState release];   /* (12-09: kept, alioth_bind_slot, as each binding below) */
	for (unsigned i = 0; i < RW_MAX_BUFFERS; i++) {
		[_vertexBuffers[i] release];
		[_fragmentBuffers[i] release];
		[_fragmentTextures[i] release];
		[_fragmentSamplers[i] release];
		[_vertexTextures[i] release];
		[_vertexSamplers[i] release];
	}
	[super dealloc];
}

/*
 * One table, two meanings, and the offset is no longer thrown away.
 *
 * Metal keeps vertex streams and the vertex stage's [[buffer(n)]] arguments in the SAME
 * table, and which an index is depends on the pipeline's vertex descriptor -- which may
 * not even be set yet when this is called. So the offset is RECORDED here and judged at
 * the draw: for a stream it is Metal's own `offset:` and goes to the library, and for a
 * buffer argument it is still unimplemented and the draw says so by name, having the
 * pipeline's own mask to tell the two apart. Dropping it here is what would draw the
 * wrong mesh out of a buffer that holds several.
 */
- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("vertex buffer %lu is past this driver's limit of %u\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		_complained = YES;
		return;
	}
	alioth_bind_slot(&_vertexBuffers[index], buffer);
	_vertexBufferOffsets[index] = offset;
	if (index + 1 > _vertexBufferCount) {
		_vertexBufferCount = (unsigned)index + 1;
	}
}

/*
 * And the fragment stage's table, which is now the same shape as the vertex one: the
 * offset is RECORDED and judged at the draw rather than refused here.
 *
 * It used to be refused on the spot, because the contract bound whole buffers and
 * ignoring an offset would read the wrong bytes quietly. An ARGUMENT BUFFER is bound
 * through this very call with an offset of its own -- Metal lets one allocation hold many
 * encodings and the offset is which one -- and whether index n is a set or a plain buffer
 * argument is the pipeline's answer and may not be known yet when this is called. So the
 * draw decides: a set takes the offset, a buffer argument with a non-zero offset is still
 * refused there, by name.
 */
- (void)setFragmentBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("fragment buffer %lu is past this driver's limit of %u\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		_complained = YES;
		return;
	}
	alioth_bind_slot(&_fragmentBuffers[index], buffer);
	_fragmentBufferOffsets[index] = offset;
	if (index + 1 > _fragmentBufferCount) {
		_fragmentBufferCount = (unsigned)index + 1;
	}
}

/* (the K40's, 11-16) the bytes in the command buffer's upload area, not a buffer of their own (-aliothUpload:...) */
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	id buffer = [_commandBuffer aliothUpload:bytes length:length offset:&offset];

	if (buffer != nil) {
		[self setVertexBuffer:buffer offset:offset atIndex:index];
	}
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	id buffer = [_commandBuffer aliothUpload:bytes length:length offset:&offset];

	if (buffer != nil) {
		[self setFragmentBuffer:buffer offset:offset atIndex:index];
	}
}

- (void)setFragmentTexture:(id)texture atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	alioth_bind_slot(&_fragmentTextures[index], texture);
	if (index + 1 > _fragmentTextureCount) {
		_fragmentTextureCount = (unsigned)index + 1;
	}
}

- (void)setFragmentSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	alioth_bind_slot(&_fragmentSamplers[index], sampler);
	if (index + 1 > _fragmentSamplerCount) {
		_fragmentSamplerCount = (unsigned)index + 1;
	}
}

/*
 * The viewport, of which exactly one half is served and the other half is declined, and the
 * split is the contract's: rwa_draw carries znear and zfar and carries no rectangle, because
 * the library's draw always covers the whole attachment.
 *
 * The depth range half is not a convenience either. It is the only thing in Metal that moves
 * a quad in z through this driver -- the generated vertex stage puts all four corners at
 * clip z = 0, and Metal's NDC z starts at 0 on the near plane, so the window depth of what
 * is drawn is znear exactly. Without it every draw here would be at depth 0 and no depth
 * test could ever be measured on the device.
 *
 * The rectangle half says so once, as it did before: a viewport silently ignored draws the
 * right triangle in the wrong place.
 */
- (void)setViewport:(MTLViewport)viewport
{
	id<MTLTexture> first = _colorCount > 0 ? _color[0] : _depth;
	NSUInteger w = [first width], h = [first height];

	/* (2026-12-12, S2.1) metal_mixed_sizes=1: "none" is the library's whole AREA (the smallest attachment), which is
	 * attachment 0 only when that is the smallest -- so a viewport is none only when it is that area */
	if (alioth_mixed_sizes && _areaWidth != 0) {
		w = _areaWidth;
		h = _areaHeight;
	}
	/* (the K40's) the rectangle is carried now (rwa_draw.viewport); the whole attachment is sent as none, which
	 * is the draw every caller before the rectangle existed made */
	_hasViewport = viewport.originX != 0.0 || viewport.originY != 0.0 || (NSUInteger)viewport.width != w ||
	    (NSUInteger)viewport.height != h;
	_viewport[0] = (float)viewport.originX;
	_viewport[1] = (float)viewport.originY;
	_viewport[2] = (float)viewport.width;
	_viewport[3] = (float)viewport.height;
	_depthRange[0] = (float)viewport.znear;
	_depthRange[1] = (float)viewport.zfar;
	_hasDepthRange = YES;
}
/* (the K40's) The rasterizer state, recorded like everything else and drawn with (rwa_draw's cull_mode, front_ccw,
 * scissor, fill_lines); they were ignored, and SceneKit and SpriteKit set all four. A scissor of the whole
 * attachment is no scissor. */
- (void)setScissorRect:(MTLScissorRect)rect
{
	id first = _colorCount != 0 ? _color[0] : _depth;
	BOOL whole = first != nil && rect.x == 0 && rect.y == 0 && rect.width >= [first width] &&
	    rect.height >= [first height];

	_scissor[0] = (unsigned)rect.x;
	_scissor[1] = (unsigned)rect.y;
	_scissor[2] = (unsigned)MIN(rect.width, UINT32_MAX);
	_scissor[3] = (unsigned)MIN(rect.height, UINT32_MAX);
	_hasScissor = !whole;
}
- (void)setCullMode:(NSUInteger)mode                  { _cullMode = mode <= MTLCullModeBack ? (unsigned)mode : 0; }
- (void)setFrontFacingWinding:(NSUInteger)winding     { _frontCCW = winding == MTLWindingCounterClockwise; }
- (void)setTriangleFillMode:(NSUInteger)mode          { _fillLines = mode == MTLTriangleFillModeLines; }

/* The depth/stencil state, recorded like the pipeline state: nothing runs at encode time,
 * so what a draw tests against is whatever was bound when that draw was encoded. A state
 * from another driver -- or nil, which is Metal's "no test, no write" -- is passed on as
 * nil, and the library draws with its own zeroed state, which is the same thing.
 * (12-09) Kept, as the pipeline is (alioth_bind_slot says why). */
- (void)setDepthStencilState:(id)state
{
	if (state != nil && ![state isKindOfClass:[AliothMetalDepthStencilState class]]) {
		rw_print("this depth/stencil state is a %s and not one of ours, so "
		         "it cannot be bound; this pass draws with no depth test\n",
		         class_getName(object_getClass(state)));
		state = nil;
	}
	alioth_bind_slot(&_depthStencilState, state);
}
/* (the K40's) the blend colour, for the pipelines whose factors are BlendColor / BlendAlpha (rwa_draw.blend_color) */
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a
{
	_blendColor[0] = r;
	_blendColor[1] = g;
	_blendColor[2] = b;
	_blendColor[3] = a;
}

- (void)recordDraw:(NSUInteger)primitive
       vertexStart:(NSUInteger)start
	     count:(NSUInteger)count
       indexBuffer:(id)indexBuffer
	 indexType:(NSUInteger)indexType
       indexOffset:(NSUInteger)indexOffset
	baseVertex:(NSInteger)baseVertex
     instanceCount:(NSUInteger)instances
      baseInstance:(NSUInteger)baseInstance
{
	AliothMetalWork *work = [[AliothMetalWork alloc] init];

	if (_pipeline == nil || (_colorCount == 0 && _depth == nil && _splitZS == nil)) {
		rw_print("this draw has %s and is dropped\n",
		         _pipeline == nil ? "no pipeline state" : "nothing to draw into");
		[work release];
		return;
	}
	/*
	 * What the contract carries in 32 bits and Metal hands over in 64. These are not
	 * limits of this driver's choosing: `index_bias` in Gallium is a signed int and
	 * instance counts there are unsigned, so a number that does not fit is a number
	 * that would be recorded as a DIFFERENT number -- a base vertex of 2^32 as 0, and
	 * an instance count of 2^32 + 3 as 3. Saying so is the only answer that is not a
	 * wrong picture.
	 */
	if (baseVertex < INT32_MIN || baseVertex > INT32_MAX || instances > UINT32_MAX ||
	    baseInstance > UINT32_MAX || count > UINT32_MAX || start > UINT32_MAX) {
		rw_print("this draw does not fit the contract's 32 bits (count %lu, "
		         "start %lu, base vertex %ld, %lu instances from %lu) and is dropped "
		         "rather than wrapped\n", (unsigned long)count, (unsigned long)start,
		         (long)baseVertex, (unsigned long)instances, (unsigned long)baseInstance);
		[work release];
		return;
	}
	/* Said at the draw and not at the pass, because it is the pipeline that knows:
	 * Metal drops a [[depth]] write when there is no depth attachment, and so does
	 * this -- but a caller measuring such a shader would otherwise be left reading a
	 * colour attachment that holds its clear value and nothing else. */
	if ([_pipeline writesDepth] && _depth == nil && !_complained) {
		rw_print("this pipeline's fragment shader stores to [[depth]] and "
		         "this pass has no depth attachment, so those writes go nowhere\n");
		_complained = YES;
	}
	/* (2026-12-12, S2.1, metal_stats=1) which textures this pipeline is drawn with, once per shape */
	alioth_census_draw(_pipeline, primitive, _fragmentTextures, _fragmentTextureCount, _color, _colorCount,
	    _fragmentSamplers, RW_MAX_BUFFERS, _depthStencilState, _stencilReference);
	/* (2026-12-23, metal_draw_trace=N) the draw's line while a frame is said: the one test it costs otherwise */
	if (__builtin_expect(alioth_trace_live, 0)) {
		[self aliothTraceDraw:primitive start:start count:count index:indexBuffer type:indexType
			       offset:indexOffset base:baseVertex instances:instances baseInstance:baseInstance];
	}
	work->render = _pipeline;
	work->colorCount = _colorCount;
	for (unsigned i = 0; i < _colorCount; i++) {
		work->color[i] = _color[i];
	}
	work->tileMask = _tileMask;
	work->tileSamples = _tileSamples;
	work->renderWidth = _renderWidth;
	work->renderHeight = _renderHeight;
	work->clears = _clears;
	for (unsigned i = 0; i < 4; i++) {
		work->clearColor[i] = _clearColor[i];
	}
	work->clearMask = _clearMask;
	memcpy(work->clearColors, _clearColors, sizeof(work->clearColors));
	work->depthClamp = _depthClamp;
	work->depth = _depth;
	work->splitZS = _splitZS;
	work->depthStencilState = _depthStencilState;
	work->clearDepth = _clearDepth;
	work->clearStencil = _clearStencil;
	work->clearsDepth = _clearsDepth;
	work->clearsStencil = _clearsStencil;
	work->stencilReference[0] = _stencilReference[0];
	work->stencilReference[1] = _stencilReference[1];
	work->depthRange[0] = _depthRange[0];
	work->depthRange[1] = _depthRange[1];
	work->hasDepthRange = _hasDepthRange;
	work->hasViewport = _hasViewport;
	for (unsigned i = 0; i < 4; i++) {
		work->viewport[i] = _viewport[i];
		work->scissor[i] = _scissor[i];
	}
	work->hasScissor = _hasScissor;
	work->cullMode = _cullMode;
	work->frontCCW = _frontCCW;
	work->fillLines = _fillLines;
	memcpy(work->blendColor, _blendColor, sizeof(work->blendColor));
	memcpy(work->depthBias, _depthBias, sizeof(work->depthBias));
	/* (the K40's) an indirect draw's arguments: read at -commit, when what wrote them is done (-runDraw) */
	work->indirectBuffer = _pendingIndirect;
	work->indirectOffset = _pendingIndirectOffset;
	_pendingIndirect = nil;
	work->primitive = (unsigned)primitive;
	work->vertexStart = (unsigned)start;
	work->vertexCount = (unsigned)count;
	work->indexBuffer = indexBuffer;
	work->indexType = (unsigned)indexType;
	work->indexBufferOffset = indexOffset;
	work->baseVertex = (int)baseVertex;
	work->instanceCount = (unsigned)instances;
	work->baseInstance = (unsigned)baseInstance;
	work->vertexBufferCount = _vertexBufferCount;
	for (unsigned i = 0; i < _vertexBufferCount; i++) {
		work->vertexBuffers[i] = _vertexBuffers[i];
		work->vertexBufferOffsets[i] = (size_t)_vertexBufferOffsets[i];
	}
	work->count = _fragmentBufferCount;
	for (unsigned i = 0; i < _fragmentBufferCount; i++) {
		work->buffers[i] = _fragmentBuffers[i];
		work->bufferOffsets[i] = (size_t)_fragmentBufferOffsets[i];
	}
	work->textureCount = _fragmentTextureCount;
	for (unsigned i = 0; i < _fragmentTextureCount; i++) {
		work->textures[i] = _fragmentTextures[i];
	}
	work->samplerCount = _fragmentSamplerCount;
	for (unsigned i = 0; i < _fragmentSamplerCount; i++) {
		work->samplers[i] = _fragmentSamplers[i];
	}
	work->vertexTextureCount = _vertexTextureCount;
	for (unsigned i = 0; i < _vertexTextureCount; i++) {
		work->vertexTextures[i] = _vertexTextures[i];
	}
	work->vertexSamplerCount = _vertexSamplerCount;
	for (unsigned i = 0; i < _vertexSamplerCount; i++) {
		work->vertexSamplers[i] = _vertexSamplers[i];
	}
	[_recorder recordWork:work];
	[work release];
	_drew = YES;
	/* (the K40's) the pass's load actions belong to its FIRST draw: every draw is its own rwa_render_draw, and
	 * one that carried the clears again cleared what the draws before it had drawn -- the depth buffer included,
	 * so a farther triangle drawn later covered a nearer one (System Check's metal.depth), and a pass of many
	 * sprites would have kept only the last. */
	_clears = NO;
	_clearMask = 0;
	_clearsDepth = NO;
	_clearsStencil = NO;
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:1 baseInstance:0];
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
	 instanceCount:(NSUInteger)instances
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:instances baseInstance:0];
}

/*
 * The rest of what MTLRenderCommandEncoder requires. Each is here for the reason the
 * device's own 44 were: a selector that is absent aborts the caller, and an application's
 * encoder sends a good many of these without thinking about it.
 *
 * The division is deliberate. A form that can be served by the single-binding path forwards
 * to it. A form that cannot be served -- the INDIRECT draws, whose whole argument list is
 * read out of a buffer the GPU may be writing -- DECLINES out loud, because drawing the
 * wrong primitives is worse than drawing none. A form that is merely state we do not vary
 * yet (store actions: we always store; residency: everything is resident) is a no-op, and
 * that is said here rather than guessed at by the next reader.
 */
- (void)setVertexBuffers:(const id *)buffers
		 offsets:(const NSUInteger *)offsets
	       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

- (void)setFragmentBuffers:(const id *)buffers
		   offsets:(const NSUInteger *)offsets
		 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}

/* The offset alone, which an application changes between draws out of one buffer. It is
 * the same table entry -setVertexBuffer:offset:atIndex: filled, so it is the same field:
 * for a stream the library honours it, and for a buffer argument the draw says it cannot
 * (it has the pipeline's mask and this method has not). */
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_vertexBufferOffsets[index] = offset;
	if (index + 1 > _vertexBufferCount) {
		_vertexBufferCount = (unsigned)index + 1;
	}
}

/* The same for the fragment stage, and now with the same answer as the vertex one: the
 * offset is recorded against the index already bound there, and the draw judges it. An
 * application that moves an argument buffer's offset between draws -- which is the
 * ordinary way to walk a table of encodings -- is doing nothing this driver has to
 * refuse. */
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	_fragmentBufferOffsets[index] = offset;
	if (index + 1 > _fragmentBufferCount) {
		_fragmentBufferCount = (unsigned)index + 1;
	}
}

/*
 * (the K40's) The vertex stage's textures and samplers, kept as the fragment stage's are and handed to the library in
 * rwa_draw.vertex, which has had room for them all along. Until 11-09 they were dropped here ("the contract binds
 * textures to the fragment stage only"), and a vertex shader that reads a texture had its draw refused: MapKit's
 * labels with a halo (GlyphWithNormalHalo's vertex function reads texture 7), 8 to 22 refusals in each run's map test.
 */
- (void)setVertexTexture:(id)texture atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	alioth_bind_slot(&_vertexTextures[index], texture);
	if (index + 1 > _vertexTextureCount) {
		_vertexTextureCount = (unsigned)index + 1;
	}
}
- (void)setVertexTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexTexture:textures[i] atIndex:range.location + i];
	}
}
- (void)setVertexSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		return;
	}
	alioth_bind_slot(&_vertexSamplers[index], sampler);
	if (index + 1 > _vertexSamplerCount) {
		_vertexSamplerCount = (unsigned)index + 1;
	}
}
- (void)setVertexSamplerState:(id)sampler
		  lodMinClamp:(float)lodMin
		  lodMaxClamp:(float)lodMax
		      atIndex:(NSUInteger)index
{
	/* (the K40's, 11-16) the binding's own lod range: a sampler made for it (-aliothWithLodMin:max:) */
	if ([sampler isKindOfClass:[AliothMetalSampler class]]) {
		sampler = [(AliothMetalSampler *)sampler aliothWithLodMin:lodMin max:lodMax];
	}
	[self setVertexSamplerState:sampler atIndex:index];
}
- (void)setVertexSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexSamplerState:samplers[i] atIndex:range.location + i];
	}
}
- (void)setFragmentTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentTexture:textures[i] atIndex:range.location + i];
	}
}
- (void)setFragmentSamplerState:(id)sampler
		    lodMinClamp:(float)lodMin
		    lodMaxClamp:(float)lodMax
			atIndex:(NSUInteger)index
{
	if ([sampler isKindOfClass:[AliothMetalSampler class]]) {
		sampler = [(AliothMetalSampler *)sampler aliothWithLodMin:lodMin max:lodMax];
	}
	[self setFragmentSamplerState:sampler atIndex:index];
}
- (void)setFragmentSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
	}
}

- (void)drawPrimitives:(NSUInteger)primitive
	   vertexStart:(NSUInteger)start
	   vertexCount:(NSUInteger)count
	 instanceCount:(NSUInteger)instances
	  baseInstance:(NSUInteger)base
{
	[self recordDraw:primitive vertexStart:start count:count indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:instances baseInstance:base];
}

/*
 * Indexed drawing, which is what every drawing call in a real application is. All three
 * direct forms are one call here, because that is what they are in Metal: the shorter two
 * are the longest with instanceCount 1, baseVertex 0 and baseInstance 0, and Metal's own
 * header documents them that way (the parameter lists are identical as far as they go).
 *
 * Nothing is checked here except what the LIBRARY cannot check: that there is an index
 * buffer at all, and that it is one of ours (its Gallium resource is what the draw needs,
 * and a buffer allocated on the kernel path has none -- -mesaBuffer is nil for it, and
 * nil in the draw would read as "not indexed", which is the vertices in the wrong order).
 * The index type, the offset against the index size, the count against the buffer's
 * length and the indices against the quad are all refused BY NAME in air_metal.c, and
 * that refusal reaches the application as the command buffer's NSError, with the numbers
 * in it. Two readers of the same rule is how the two drift apart.
 */
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
		instanceCount:(NSUInteger)instances
		   baseVertex:(NSInteger)baseVertex
		 baseInstance:(NSUInteger)baseInstance
{
	if (buffer == nil) {
		rw_print("an indexed draw with no index buffer is refused rather "
		         "than drawn as if the indices were 0, 1, 2, ...\n");
		return;
	}
	[self recordDraw:primitive vertexStart:0 count:count indexBuffer:buffer
		indexType:type indexOffset:offset baseVertex:baseVertex
	    instanceCount:instances baseInstance:baseInstance];
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
{
	[self drawIndexedPrimitives:primitive indexCount:count indexType:type
			indexBuffer:buffer indexBufferOffset:offset instanceCount:1
			 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		   indexCount:(NSUInteger)count
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
		instanceCount:(NSUInteger)instances
{
	[self drawIndexedPrimitives:primitive indexCount:count indexType:type
			indexBuffer:buffer indexBufferOffset:offset
		      instanceCount:instances baseVertex:0 baseInstance:0];
}

/*
 * The INDIRECT forms: the draw's whole argument list out of a buffer, MTLDrawPrimitives-
 * IndirectArguments (vertexCount, instanceCount, vertexStart, baseInstance) or MTLDraw-
 * IndexedPrimitivesIndirectArguments (indexCount, instanceCount, indexStart, baseVertex,
 * baseInstance), 32-bit words at an offset.
 *
 * They declined, because the point of an indirect draw is a count the GPU writes and a count
 * read at ENCODE time would be the wrong one. (The K40, 2026-11-09:) they are recorded with
 * the buffer and read at -commit instead, when the work before them in the command buffer
 * has been finished on the GPU (-runDraw), so a count a kernel wrote earlier is the count
 * drawn; the draw then takes the same validated road as any other.
 */
- (void)drawPrimitives:(NSUInteger)primitive
	indirectBuffer:(id)indirectBuffer
  indirectBufferOffset:(NSUInteger)offset
{
	if (indirectBuffer == nil) {
		return;
	}
	_pendingIndirect = indirectBuffer;
	_pendingIndirectOffset = offset;
	[self recordDraw:primitive vertexStart:0 count:1 indexBuffer:nil indexType:0
	     indexOffset:0 baseVertex:0 instanceCount:1 baseInstance:0];
	_pendingIndirect = nil;
}
- (void)drawIndexedPrimitives:(NSUInteger)primitive
		    indexType:(NSUInteger)type
		  indexBuffer:(id)buffer
	    indexBufferOffset:(NSUInteger)offset
	       indirectBuffer:(id)indirectBuffer
	 indirectBufferOffset:(NSUInteger)indirectOffset
{
	if (indirectBuffer == nil || buffer == nil) {
		return;
	}
	_pendingIndirect = indirectBuffer;
	_pendingIndirectOffset = indirectOffset;
	[self recordDraw:primitive vertexStart:0 count:1 indexBuffer:buffer indexType:type
	     indexOffset:offset baseVertex:0 instanceCount:1 baseInstance:0];
	_pendingIndirect = nil;
}

/* Raster state the contract does not carry yet. Collected here with one line each so that
 * the next person can see at a glance what the draw ignores. */
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count
{
	/* (W10 P7.1: counted and said by alioth_refused, which replaced this encoder's own line) */
	if (count > 1) {
		[self aliothRefused:RF_VIEWPORTS call:_cmd what:"more than one viewport is not implemented; the first one is "
			"taken"];
	}
	if (count >= 1 && viewports != NULL) {
		[self setViewport:viewports[0]];
	}
}
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count
{
	/* one viewport here, so the first rectangle (as -setViewports:count: takes the first viewport) -- (W10 P7.1) and
	 * the rest counted, where they went unsaid */
	if (count > 1) {
		[self aliothRefused:RF_VIEWPORTS call:_cmd what:"more than one scissor rectangle is not implemented; the first "
			"one is taken"];
	}
	if (rects != NULL && count != 0) {
		[self setScissorRect:rects[0]];
	}
}
/* MTLDepthClipModeClip is what the library's rasterizer state does (depth_clip_near and
 * _far are both on); MTLDepthClipModeClamp, which keeps a primitive outside the depth range
 * and clamps its z instead, is a different picture and the contract has nowhere to ask for
 * it. Said once rather than ignored. */
/* (the K40's, 11-16) MTLDepthClipModeClamp: fragments beyond the near and far planes are kept and their depth clamped
 * to the range (a shadow map's casters behind the light's near plane) -- Gallium's depth_clip_near/far off and
 * depth_clamp on, rwa_draw.depth_clamp (a library with RWA_DRAW_DEPTH_CLAMP). It was said and clipped until then. */
- (void)setDepthClipMode:(NSUInteger)mode
{
	_depthClamp = mode == MTLDepthClipModeClamp;
	if (_depthClamp && !(mesa.draw_features != NULL && (mesa.draw_features() & RWA_DRAW_DEPTH_CLAMP)) &&
	    !_complained) {
		rw_print("MTLDepthClipModeClamp needs a compiler library with depth clamping; this pass clips "
		         "against the depth range instead of clamping to it\n");
		_complained = YES;
	}
}
/* (the K40's) Gallium's polygon offset, number for number (rwa_draw.depth_bias): a shadow map's bias */
- (void)setDepthBias:(float)bias slopeScale:(float)scale clamp:(float)clamp
{
	_depthBias[0] = bias;
	_depthBias[1] = scale;
	_depthBias[2] = clamp;
}
/* The stencil reference, which Metal keeps on the encoder and not in the state object, so
 * it is recorded with the draw like the clear colour. */
- (void)setStencilReferenceValue:(uint32_t)value
{
	_stencilReference[0] = value;
	_stencilReference[1] = value;
}
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back
{
	_stencilReference[0] = front;
	_stencilReference[1] = back;
}
/* (the K40's, 11-16) a step in the buffer's order (AliothMetalQuery says the rest) */
- (void)setVisibilityResultMode:(NSUInteger)mode offset:(NSUInteger)offset
{
	if (mode != 0 && _visibility == nil) {
		RW_ONCE("visibility results asked for in a pass with no visibilityResultBuffer (Metal's validation error); "
			"nothing is counted\n");
		return;
	}
	if (mode == _visMode && (mode == 0 || offset == _visOffset)) {
		return;
	}
	AliothMetalQuery *q = [[AliothMetalQuery alloc] init];

	q->mode = mode;
	q->offset = offset;
	q->buffer = [_visibility retain];
	q->pass = _pass;
	[_recorder recordBlit:q];
	[q release];
	_visUsed = YES;
	_visMode = mode;
	_visOffset = offset;
}
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const void *)mappings
{
	(void)mappings;
	/* (W10 P7.1) more than one view went unsaid here: counted */
	if (count > 1) {
		[self aliothRefused:RF_AMPLIFICATION call:_cmd what:"vertex amplification to more than one view is not "
			"implemented; this pass draws one"];
	}
}

/*
 * Colour attachments are always stored, so their store action records nothing: keeping the
 * contents is a superset of every store action Metal has (DontCare only permits leaving them
 * undefined).
 *
 * (The K40's, 11-16) The DEPTH/STENCIL attachment's DontCare is honoured: at -endEncoding the
 * pass records a discard, and the GPU then skips writing the attachment out of its tile memory
 * at the pass's end (Gallium's invalidate_resource, freedreno's batch->resolve) -- for a
 * full-screen Depth32Float, 11 MB written and later read back per pass for nothing. Not when
 * the pass resolves the depth (the resolve reads what is stored), not for a sub-encoder of a
 * parallel pass (the next sub-encoder draws on), and not for an IOSurface's texture.
 */
- (void)setColorStoreAction:(NSUInteger)action atIndex:(NSUInteger)index
{
	/* (2026-12-22, diagnosis: Yamanote's strips) a late colour store action is said, the first 4 of a process: a
	 * StoreAndMultisampleResolve (3) given here to a pass resolved in the tiles asks for samples this road never
	 * writes (metal_tile_unresolve=1 copies the resolve back before a later Load) */
	static int said;

	if (index < 8 && __atomic_fetch_add(&said, 1, __ATOMIC_RELAXED) < 4) {
		rw_print("a late colour store action %lu for attachment %lu (%s)\n", (unsigned long)action,
		    (unsigned long)index, (_tileMask & (1u << index)) != 0 ? "resolved in the tiles" : "stored");
	}
	/* (2027-01-01) a resolve asked for now is recorded at -endEncoding like one the descriptor asked for. Until then
	 * it was said above and never done */
	if (index < 8 && (action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve) &&
	    (_tileMask & (1u << index)) == 0 && _resolve[index] == nil) {
		_resolve[index] = _resolveLate[index];
		if (_resolve[index] == nil) {
			RW_ONCE("a late colour store action asks for a resolve with no resolveTexture; nothing is resolved\n");
		}
	} else if (index < 8 && _resolveLate[index] != nil && action != MTLStoreActionMultisampleResolve &&
		   action != MTLStoreActionStoreAndMultisampleResolve) {
		_resolve[index] = nil;      /* (the last action given counts) */
	}
	/* (2026-12-23, metal_draw_trace=N) and every one, while a frame is said */
	if (__builtin_expect(alioth_trace_live, 0) && index < 8) {
		alioth_trace_say(NO, "pass %u: colour %lu given store action %lu late (%s)", _tracePass,
		    (unsigned long)index, (unsigned long)action,
		    (_tileMask & (1u << index)) != 0 ? "resolved in the tiles" : "stored");
	}
}
/* (the K40's, 11-16) a store action given late (MTLStoreActionUnknown at the start) counts for -endEncoding's discard */
- (void)setDepthStoreAction:(NSUInteger)action
{
	_depthStore = action;
	if ((action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve) &&
	    _depthResolve == nil) {
		_depthResolve = _depthResolveLate;     /* (2027-01-01: as for a colour attachment, above) */
	} else if (_depthResolveLate != nil && action != MTLStoreActionMultisampleResolve &&
		   action != MTLStoreActionStoreAndMultisampleResolve) {
		_depthResolve = nil;
	}
}
- (void)setStencilStoreAction:(NSUInteger)action               { _stencilStore = action; }
- (void)setColorStoreActionOptions:(NSUInteger)options atIndex:(NSUInteger)index
{
	(void)options; (void)index;
}
- (void)setDepthStoreActionOptions:(NSUInteger)options         { (void)options; }
- (void)setStencilStoreActionOptions:(NSUInteger)options       { (void)options; }

/* Residency: every allocation here is resident for its lifetime, so there is nothing to
 * make resident. */
/*
 * RESIDENCY, which on this driver is nothing to arrange, and that is worth saying rather
 * than implementing in silence.
 *
 * In Metal these calls exist because an argument buffer holds raw handles: the GPU reads
 * them, so the resources they name have to be made resident separately. Here every member
 * of every set is bound explicitly from the encoder's record (air_metal.h), so a resource
 * that is encoded is bound and a resource that is not encoded is a refusal at the draw --
 * there is no third state for residency to be about. What the application still owes is
 * what Metal makes it owe: keeping the resource alive, and this driver turns a resource
 * destroyed after it was encoded into a sentence rather than a read of freed memory.
 *
 * (12-10, W10 P4.3) One thing they do say here, with metal_nocopy=1: a mirror (a no-copy
 * buffer, a texture over caller memory) named is filled from the caller's memory for the
 * command buffer and, when the usage has MTLResourceUsageWrite, copied back after it --
 * what an argument buffer reaches is otherwise not among what its draws bind.
 */
- (void)useResource:(id)resource usage:(NSUInteger)usage stages:(NSUInteger)stages
{
	(void)stages;
	[_commandBuffer aliothMirrorUse:resource usage:usage];
}
- (void)useResource:(id)resource usage:(NSUInteger)usage
{
	RW_ONCE("-useResource: is a no-op here: every member of an argument "
		"buffer is bound explicitly from what the encoder recorded, so there is no "
		"residency to arrange and no handle for the GPU to follow\n");
	[_commandBuffer aliothMirrorUse:resource usage:usage];
}
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(NSUInteger)usage
{
	for (NSUInteger i = 0; resources != NULL && i < count; i++) {
		[_commandBuffer aliothMirrorUse:resources[i] usage:usage];
	}
}
- (void)useResources:(const id *)resources
	       count:(NSUInteger)count
	       usage:(NSUInteger)usage
	      stages:(NSUInteger)stages
{
	(void)stages;
	[self useResources:resources count:count usage:usage];
}
- (void)useHeap:(id)heap
{
	(void)heap;
	RW_ONCE("-useHeap: is a no-op here, for -useResource:'s reason: a heap's allocations are "
		"each resident for their lifetime\n");
}
- (void)useHeap:(id)heap stages:(NSUInteger)stages             { (void)heap; (void)stages; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count     { (void)heaps; (void)count; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count stages:(NSUInteger)stages
{
	(void)heaps; (void)count; (void)stages;
}

/*
 * THE REST OF WHAT <MTLRenderCommandEncoder> AND <MTLRenderCommandEncoderSPI> REQUIRE.
 *
 * 125 + 34 required methods between them, read out of the cache rather than the runtime
 * (MTLRenderCommandEncoderSPI is declared in AGXMetalA11.bundle, so no process on this
 * phone has it; tools/metal/owes.py does the subtraction). 48 of them had no answer
 * anywhere in this chain before this section, and an answer is the difference between a
 * daemon that keeps running and one launchd restarts for ever.
 *
 * Each one either serves, or refuses and says so once. Nothing here claims.
 */

/* Served, by forwarding: Metal's own shorthands for what this encoder already does. */
- (void)setFragmentTexture:(id)texture
	   atTextureIndex:(NSUInteger)textureIndex
	     samplerState:(id)sampler
	   atSamplerIndex:(NSUInteger)samplerIndex
{
	[self setFragmentTexture:texture atIndex:textureIndex];
	[self setFragmentSamplerState:sampler atIndex:samplerIndex];
}
- (void)setFragmentSamplerStates:(const id *)samplers
		    lodMinClamps:(const float *)lodMin
		    lodMaxClamps:(const float *)lodMax
		       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setFragmentSamplerState:samplers[i] lodMinClamp:lodMin[i]
				  lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}
- (void)setVertexSamplerStates:(const id *)samplers
		  lodMinClamps:(const float *)lodMin
		  lodMaxClamps:(const float *)lodMax
		     withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setVertexSamplerState:samplers[i] lodMinClamp:lodMin[i]
				lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}
/* The SPI spelling of -setDepthClipMode:, which already says what it cannot do. */
- (void)setDepthClipModeSPI:(NSUInteger)mode { [self setDepthClipMode:mode]; }

/*
 * Served by construction, which is a different thing from ignored.
 *
 * A barrier and a fence both say "do not start this until that has finished". Everything
 * this driver submits goes to the kernel's single msm ring in the order it was committed,
 * and a command buffer's recorded work runs inside one -commit; there is no second queue
 * and no reordering, so the ordering a barrier asks for is already the only ordering there
 * is. If that ever stops being true -- a second ring, or work submitted from -endEncoding
 * -- these stop being correct, which is why it is written down here and not assumed.
 */
- (void)memoryBarrierWithScope:(NSUInteger)scope
		   afterStages:(NSUInteger)after
		  beforeStages:(NSUInteger)before
{
	(void)scope; (void)after; (void)before;
}
- (void)memoryBarrierWithResources:(const id *)resources
			     count:(NSUInteger)count
		       afterStages:(NSUInteger)after
		      beforeStages:(NSUInteger)before
{
	(void)resources; (void)count; (void)after; (void)before;
}
- (void)textureBarrier { }
- (void)updateFence:(id)fence afterStages:(NSUInteger)stages
{
	(void)fence; (void)stages;
}
- (void)waitForFence:(id)fence beforeStages:(NSUInteger)stages
{
	(void)fence; (void)stages;
}

/* Answers about this pass, and they are answers rather than placeholders: the attachments
 * are real textures in real memory (nothing memoryless), and there is no tile pipeline at
 * all, so there is no tile size to report. Zero is the only honest number for a feature
 * that does not exist -- a plausible 32x32 would be a claim, and the device already answers
 * no to every tile-shading query, so a caller that asks this has already been told. */
- (BOOL)isMemorylessRender { return NO; }
- (NSUInteger)tileWidth    { return 0; }
- (NSUInteger)tileHeight   { return 0; }

/* Refused, each with its name in the log once.
 *
 * Tessellation: the library has no tessellator, so a patch draw records nothing. Said out
 * loud because a draw that silently does nothing is the one failure this driver has already
 * paid for twice (docs/metal.md 10.21, 10.26).
 *
 * (2026-12-10, W10 P7.1) Every one of these refusals goes through -aliothRefused:call:what: -- counted by feature,
 * said once with the call, and with metal_strict=1 recorded so that the command buffer fails at that point. */
- (void)aliothRefused:(unsigned)feature call:(SEL)call what:(const char *)what
{
	if (alioth_refused(feature, self, call, what)) {
		alioth_refusal_record(_recorder, feature, self, call);
	}
}
- (void)aliothNoTessellation:(SEL)call
{
	[self aliothRefused:RF_TESSELLATION call:call what:"the library has no tessellator; this patch draw records "
		"nothing"];
}
- (void)drawPatches:(NSUInteger)controlPoints
	 patchStart:(NSUInteger)start
	 patchCount:(NSUInteger)count
   patchIndexBuffer:(id)indexBuffer
patchIndexBufferOffset:(NSUInteger)offset
      instanceCount:(NSUInteger)instances
       baseInstance:(NSUInteger)baseInstance
{
	(void)controlPoints; (void)start; (void)count; (void)indexBuffer; (void)offset;
	(void)instances; (void)baseInstance;
	[self aliothNoTessellation:_cmd];
}
- (void)drawPatches:(NSUInteger)controlPoints
   patchIndexBuffer:(id)indexBuffer
patchIndexBufferOffset:(NSUInteger)offset
     indirectBuffer:(id)indirectBuffer
indirectBufferOffset:(NSUInteger)indirectOffset
{
	(void)controlPoints; (void)indexBuffer; (void)offset; (void)indirectBuffer;
	(void)indirectOffset;
	[self aliothNoTessellation:_cmd];
}
- (void)drawIndexedPatches:(NSUInteger)controlPoints
		patchStart:(NSUInteger)start
		patchCount:(NSUInteger)count
	  patchIndexBuffer:(id)indexBuffer
    patchIndexBufferOffset:(NSUInteger)offset
   controlPointIndexBuffer:(id)controlPointBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointOffset
	     instanceCount:(NSUInteger)instances
	      baseInstance:(NSUInteger)baseInstance
{
	(void)controlPoints; (void)start; (void)count; (void)indexBuffer; (void)offset;
	(void)controlPointBuffer; (void)controlPointOffset; (void)instances;
	(void)baseInstance;
	[self aliothNoTessellation:_cmd];
}
- (void)drawIndexedPatches:(NSUInteger)controlPoints
	  patchIndexBuffer:(id)indexBuffer
    patchIndexBufferOffset:(NSUInteger)offset
   controlPointIndexBuffer:(id)controlPointBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointOffset
	    indirectBuffer:(id)indirectBuffer
      indirectBufferOffset:(NSUInteger)indirectOffset
{
	(void)controlPoints; (void)indexBuffer; (void)offset; (void)controlPointBuffer;
	(void)controlPointOffset; (void)indirectBuffer; (void)indirectOffset;
	[self aliothNoTessellation:_cmd];
}
- (void)setTessellationFactorBuffer:(id)buffer
			     offset:(NSUInteger)offset
		     instanceStride:(NSUInteger)stride
{
	(void)buffer; (void)offset; (void)stride;
	[self aliothNoTessellation:_cmd];
}
- (void)setTessellationFactorScale:(float)scale
{
	(void)scale;
	[self aliothNoTessellation:_cmd];
}

/* Indirect command buffers: a buffer of commands the GPU reads for itself. The device
 * answers no to every indirect-command-buffer query, so this is a path a correct caller
 * does not take; the draws in it would be lost silently if it did. */
- (void)aliothNoIndirectCommands:(SEL)call
{
	[self aliothRefused:RF_ICB call:call what:"indirect command buffers are not implemented; the commands in this "
		"one are not executed"];
}
- (void)executeCommandsInBuffer:(id)buffer withRange:(NSRange)range
{
	(void)buffer; (void)range;
	[self aliothNoIndirectCommands:_cmd];
}
- (void)executeCommandsInBuffer:(id)buffer
		 indirectBuffer:(id)indirectBuffer
	   indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)indirectBuffer; (void)offset;
	[self aliothNoIndirectCommands:_cmd];
}

/* Tile shading and imageblocks: a whole second pipeline kind (a tile function that runs over
 * the pass's imageblock), which this driver does not have. Every binding of it is refused
 * together, because one of them answering and the rest not would be worse than all of them
 * refusing: a tile dispatch would then run with half its bindings. */
- (void)aliothNoTileShading:(SEL)call
{
	[self aliothRefused:RF_TILE call:call what:"tile shading and imageblocks are not implemented; this tile binding "
		"or dispatch is dropped"];
}
- (void)dispatchThreadsPerTile:(MTLSize)size
{
	(void)size;
	[self aliothNoTileShading:_cmd];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length
			    offset:(NSUInteger)offset
			   atIndex:(NSUInteger)index
{
	(void)length; (void)offset; (void)index;
	[self aliothNoTileShading:_cmd];
}
- (void)setTileBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self aliothNoTileShading:_cmd];
}
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self aliothNoTileShading:_cmd];
}
- (void)setTileBuffers:(const id *)buffers
	       offsets:(const NSUInteger *)offsets
	     withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self aliothNoTileShading:_cmd];
}
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self aliothNoTileShading:_cmd];
}
- (void)setTileTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self aliothNoTileShading:_cmd];
}
- (void)setTileTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self aliothNoTileShading:_cmd];
}
- (void)setTileSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self aliothNoTileShading:_cmd];
}
- (void)setTileSamplerState:(id)sampler
		lodMinClamp:(float)lodMin
		lodMaxClamp:(float)lodMax
		    atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self aliothNoTileShading:_cmd];
}
- (void)setTileSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self aliothNoTileShading:_cmd];
}
- (void)setTileSamplerStates:(const id *)samplers
		lodMinClamps:(const float *)lodMin
		lodMaxClamps:(const float *)lodMax
		   withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self aliothNoTileShading:_cmd];
}

/* Function tables: pointers to shader functions, which an AIR module of ours never names
 * and the device answers no to (no ray tracing, no function pointers). A table bound here
 * would be a table a shader cannot call. */
- (void)aliothNoFunctionTables:(SEL)call
{
	[self aliothRefused:RF_FUNCTION_TABLES call:call what:"visible and intersection function tables are not "
		"implemented; this binding is dropped"];
}
- (void)setVertexVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setVertexVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setFragmentVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setFragmentVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setTileVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setTileVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setVertexIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setVertexIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setFragmentIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setFragmentIntersectionFunctionTables:(const id *)tables
			      withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setTileIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setTileIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoFunctionTables:_cmd];
}

/* A line width other than 1 would change the picture, so it is said; the rasterizer this
 * driver drives has one width. */
- (void)setLineWidth:(float)width
{
	if (width != 1.0f) {
		[self aliothRefused:RF_LINE_WIDTH call:_cmd what:"a line width other than 1 is not implemented; lines are "
			"one pixel wide"];
	}
}

/* Vertex amplification: one vertex shader run writing several positions (what stereo
 * rendering uses). The device answers 1 to -supportsVertexAmplificationCount:, so the only
 * mode a correct caller sets is the one that amplifies nothing. */
- (void)setVertexAmplificationMode:(NSUInteger)mode value:(NSUInteger)value
{
	if (value > 1) {
		[self aliothRefused:RF_AMPLIFICATION call:_cmd what:"vertex amplification to more than one view is not "
			"implemented; this pass draws one"];
	}
	(void)mode;
}

/* Counter sampling: the device has no counter sets (every query answers nil or zero), so
 * there is no sample buffer this could write into. (W10 P7.1: counted, as a call that
 * writes nothing.) */
- (void)sampleCountersInBuffer:(id)buffer
		  atSampleIndex:(NSUInteger)index
		    withBarrier:(BOOL)barrier
{
	(void)buffer; (void)index; (void)barrier;
	[self aliothRefused:RF_COUNTERS call:_cmd what:"the device has no counter sets; nothing is sampled"];
}

/*
 * MESH AND OBJECT STAGE BINDINGS, AND WHY THEY ARE HERE AT ALL.
 *
 * These 26 are not missing from the chain: _MTLCommandEncoder has an entry for every one of
 * them. Each entry is one of Apple's ABSTRACT methods -- a body that calls
 * doesNotRecognizeSelector: -- and that is the trap docs/metal.md 10.1 was written about:
 * `respondsToSelector:` answers YES, the method list lists it, and the abort when it is
 * called names the RECEIVER, so the log would read "-[AliothMetalRenderEncoder
 * setMeshTexture:atIndex:]: unrecognized selector" and send the next reader looking for a
 * method that is not the problem. An entry in a method table is not behaviour, and the only
 * way to tell these apart from working methods is to read the bodies out of the cache
 * (tools/metal/protometh.py --verdicts, which found exactly 28 of them under this driver's
 * classes: these, -commitWithDeadline: and -setThreadgroupPackingDisabled:).
 *
 * A mesh pipeline is two stages before the fragment one -- an object stage that decides how
 * much geometry to make and a mesh stage that makes it. This driver compiles a vertex and a
 * fragment function and nothing else, and the device answers no when asked whether mesh
 * shaders are supported, so there is no stage for any of this to bind to. They are refused
 * together for the same reason the tile bindings are: half of a stage's bindings arriving
 * would be worse than none.
 */
- (void)aliothNoMeshStages:(SEL)call
{
	[self aliothRefused:RF_MESH call:call what:"mesh and object shader stages are not implemented (the device "
		"answers no to them); this binding is dropped"];
}
- (void)setObjectBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectBuffers:(const id *)buffers
		 offsets:(const NSUInteger *)offsets
	       withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectBytes:(const void *)bytes
		length:(NSUInteger)length
	       atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectSamplerState:(id)sampler
		  lodMinClamp:(float)lodMin
		  lodMaxClamp:(float)lodMax
		      atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectSamplerStates:(const id *)samplers
		  lodMinClamps:(const float *)lodMin
		  lodMaxClamps:(const float *)lodMax
		     withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)length; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)buffer; (void)offset; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	(void)offset; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshBuffers:(const id *)buffers
	       offsets:(const NSUInteger *)offsets
	     withRange:(NSRange)range
{
	(void)buffers; (void)offsets; (void)range;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	(void)bytes; (void)length; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshTexture:(id)texture atIndex:(NSUInteger)index
{
	(void)texture; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshTextures:(const id *)textures withRange:(NSRange)range
{
	(void)textures; (void)range;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	(void)sampler; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshSamplerState:(id)sampler
		lodMinClamp:(float)lodMin
		lodMaxClamp:(float)lodMax
		    atIndex:(NSUInteger)index
{
	(void)sampler; (void)lodMin; (void)lodMax; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	(void)samplers; (void)range;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshSamplerStates:(const id *)samplers
		lodMinClamps:(const float *)lodMin
		lodMaxClamps:(const float *)lodMax
		   withRange:(NSRange)range
{
	(void)samplers; (void)lodMin; (void)lodMax; (void)range;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoMeshStages:_cmd];
}
/*
 * The last four of the mesh group are OPTIONAL members of <MTLRenderCommandEncoderSPI>, and
 * optional is the worse case rather than the lighter one: an optional method is the one
 * Apple asks about with respondsToSelector: before sending it, and an abstract entry in
 * _MTLCommandEncoder makes that question answer YES. So the probe passes, the call goes
 * out, and the abort names our class for a method we were never asked to have. Overriding
 * them turns the yes into a yes that is true.
 */
- (void)setMeshIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setMeshAccelerationStructure:(id)structure atBufferIndex:(NSUInteger)index
{
	(void)structure; (void)index;
	[self aliothNoMeshStages:_cmd];
}
- (void)setObjectAccelerationStructure:(id)structure atBufferIndex:(NSUInteger)index
{
	(void)structure; (void)index;
	[self aliothNoMeshStages:_cmd];
}

/* A split handler is called when Metal splits one render pass into several submissions,
 * which this driver never does: a pass is one draw list and one submission. */
- (void)addSplitHandler:(void (^)(id, NSUInteger, NSUInteger))handler
{
	(void)handler;
	RW_ONCE("a render-pass split handler was installed; this driver never "
		"splits a pass, so it will not be called\n");
}

/*
 * Ending a pass is Apple's bookkeeping, and this override used to skip it.
 * `_MTLCommandEncoder` RETAINS the command buffer in -initWithCommandBuffer: -- the
 * designated initialiser this driver sends to super -- and releases it in exactly one place,
 * the tail of its own -endEncoding (0x181a1f4a8: `objc_release(_commandBuffer);
 * _commandBuffer = nil`). An override that does nothing leaves that ivar set, and Apple's
 * -dealloc checks it:
 *
 *   0x181a1e5f4  cbz x8, +124      ; _commandBuffer nil -> nothing to say
 *   0x181a1e610  MTLReportFailure(0, "-[_MTLCommandEncoder dealloc]", 131,
 *                                 @"Command encoder released without endEncoding")
 *
 * and MTLReportFailure here is an abort(). That is the whole of logs/214841-run.log: that
 * line 86 times and 43 aborts of backboardd, one every ten seconds, all from
 * CA::OGL::MetalContext::warmup_shaders -- which for each attachment combination it warms
 * opens a render encoder, ends it immediately, and pops the autorelease pool it made it in
 * (0x188476304, 0x188476308, then the pop whose return address is +1064). So every warmed
 * pass cost one abort. It also leaked a retain on every command buffer any encoder touched,
 * which is the quieter half of the same mistake.
 *
 * So the superclass is called, and what that runs for us is measured rather than hoped --
 * every step is Apple's own code, and the long middle of the function is skipped:
 *
 *   [_commandBuffer executeSynchronizationNotifications:1]   real; our list is empty
 *   [_commandBuffer setCurrentCommandEncoder:nil]            real; an ivar write
 *   _isProgressTrackingEncoder is 0, so no short cut through, and then
 *   [_commandBuffer errorOptions] with bit 0 clear jumps straight to the tail
 *   objc_release(_commandBuffer); _commandBuffer = nil
 *
 * Calling it twice is safe: the second time every message goes to a nil ivar and the release
 * is a release of nil. The one branch not taken is framework-assisted error tracking
 * (`errorOptions` bit 0, MTLCommandBufferErrorOptionEncoderExecutionStatus): it would build
 * an `_MTLCommandBufferEncoderInfo` and ask this encoder -getDriverUniqueID, which is a
 * one-instruction forward to -globalTraceObjectID. Nothing here turns that option on, and if
 * something ever does, that selector is where to look.
 *
 * What this deliberately does NOT do is seal the encoder. Metal calls encoding after
 * -endEncoding undefined, and this driver would still record it; refusing that is separate
 * work and nothing has asked for it.
 *
 * (The K40, 2026-11-08: a pass that clears and draws nothing -- an application's first frame
 * of one colour -- did nothing at all here, its clear being made only on the way to a draw.
 * Such a pass is recorded now as work of its own, the first time -endEncoding is called,
 * and the command buffer has the compiler library clear the attachments, rwa_render_clear.
 * CoreAnimation's warmed passes, if this driver ever serves the window server, clear nothing.)
 */
- (void)endEncoding
{
	/*
	 * (the K40's, 11-16) a pass meant to resolve in the tiles that drew nothing: its clear goes to the multisample
	 * texture it named and is resolved by a blit as before (a one-sample colour surface and a multisample depth one
	 * in one framebuffer would disagree on the sample count, and only a draw brings the surface of the right count)
	 */
	for (unsigned i = 0; !_ended && !_drew && _tileMask != 0 && i < _colorCount; i++) {
		if (_tileMask & (1u << i)) {
			if (!(_proxyMask & (1u << i))) {
				_resolve[i] = _color[i];        /* (a proxy's pass keeps the drawable in _resolve[i]) */
			}
			_color[i] = _msaa[i];
		}
	}
	if (!_drew) {
		_tileMask = _proxyMask = 0;
	}
	/* (the K40's, 11-16) a visibility query still on ends with the pass */
	if (!_ended && _visUsed) {
		/* Explicit disable inside a pass must not split its accumulated count. */
		AliothMetalQuery *q = [[AliothMetalQuery alloc] init];
		q->endPass = YES;
		[_recorder recordBlit:q];
		[q release];
		_visMode = 0;
	}
	if (!_ended && !_drew && (_clears || _clearsDepth || _clearsStencil) &&
	    (_colorCount != 0 || _depth != nil || _splitZS != nil)) {
		AliothMetalWork *work = [[AliothMetalWork alloc] init];

		work->clearOnly = YES;
		work->colorCount = _colorCount;
		for (unsigned i = 0; i < _colorCount; i++) {
			work->color[i] = _color[i];
		}
		work->clears = _clears;
		for (unsigned i = 0; i < 4; i++) {
			work->clearColor[i] = _clearColor[i];
		}
		work->clearMask = _clearMask;
		memcpy(work->clearColors, _clearColors, sizeof(work->clearColors));
		work->depth = _depth;
		work->splitZS = _splitZS;
		work->clearDepth = _clearDepth;
		work->clearStencil = _clearStencil;
		work->clearsDepth = _clearsDepth;
		work->clearsStencil = _clearsStencil;
		[_recorder recordWork:work];
		[work release];
	}
	/* (the K40's) the pass's resolves, after its work in the command buffer's order */
	for (unsigned i = 0; !_ended && i <= _colorCount; i++) {
		id from = i < _colorCount ? _color[i] : _depth;
		id to = i < _colorCount ? _resolve[i] : _depthResolve;

		if (from == nil || to == nil) {
			continue;
		}
		AliothMetalBlit *b = [[AliothMetalBlit alloc] init];

		b->kind = ALIOTH_BLIT_RESOLVE;
		b->source = [from retain];
		b->destination = [to retain];
		[_recorder recordBlit:b];
		[b release];
	}
	/*
	 * (the K40's, 11-16) The depth/stencil attachment let go when the pass's store actions say its contents are not
	 * wanted (the comment above -setColorStoreAction: says why and when not). Both aspects the texture has must be
	 * DontCare: a pass naming only the depth of a depth+stencil texture leaves the stencil to be kept.
	 */
	if (!_ended && _splitZS != nil && _recorder == (id)_commandBuffer) {
		alioth_record_split_finish(_commandBuffer, _splitZS, _depthStore, _stencilStore);
	}
	if (!_ended && _splitZS == nil && _drew && _depth != nil && _depthResolve == nil &&
	    _recorder == (id)_commandBuffer && mesa.texture_discard != NULL) {
		NSUInteger zf = [_depth pixelFormat];
		BOOL hasDepth = zf != MTLPixelFormatStencil8;
		BOOL hasStencil = zf != MTLPixelFormatDepth32Float && zf != MTLPixelFormatDepth16Unorm;
		BOOL depthGoes = hasDepth ? _depthNamed && _depthStore == MTLStoreActionDontCare : YES;
		BOOL stencilGoes = hasStencil ? _stencilNamed && _stencilStore == MTLStoreActionDontCare : YES;

		if (depthGoes && stencilGoes) {
			AliothMetalWork *work = [[AliothMetalWork alloc] init];

			work->discard = YES;
			work->depth = _depth;
			[_recorder recordWork:work];
			[work release];
		}
	}
	/* (2026-12-23, metal_draw_trace=N) the pass's end, while a frame is said (a pass begun in it) */
	if (__builtin_expect(alioth_trace_live, 0) && !_ended && _tracePass != 0) {
		[self aliothTracePassEnd];
	}
	_ended = YES;
	[super endEncoding];
}

@end

/*
 * (the K40's) One sub-encoder's work, kept until its parallel encoder ends: a parallel pass's sub-encoders may encode
 * at the same time on different threads, and Metal runs them in the order they were MADE, not the order their
 * commands arrive -- so each records here, and -[AliothMetalParallelRenderEncoder endEncoding] hands the lists to the
 * command buffer one after the other. A work's references are kept from the moment it is recorded, as the command
 * buffer's own -recordWork: keeps them.
 */
@interface AliothMetalRecorder : NSObject {
@public
	NSMutableArray *items;
}
@end

@implementation AliothMetalRecorder

- (instancetype)init
{
	if ((self = [super init]) != nil) {
		items = [[NSMutableArray alloc] init];
	}
	return self;
}

- (void)dealloc
{
	[items release];
	[super dealloc];
}

- (void)recordWork:(AliothMetalWork *)work
{
	[work aliothRetainReferences];
	@synchronized (self) {
		[items addObject:work];
	}
}

- (void)recordBlit:(id)blit
{
	@synchronized (self) {
		[items addObject:blit];
	}
}

@end

/*
 * (the K40's) MTLParallelRenderCommandEncoder: one render pass encoded by several sub-encoders, each on a thread of
 * the application's (Unreal's Metal back end, Unity's graphics jobs). It answered nil, and an engine that asks for one
 * does not expect nil. Each -renderCommandEncoder is an ordinary render encoder of this driver over the same pass --
 * the first with the pass's load actions, the later ones loading what the earlier ones drew -- recording into its own
 * AliothMetalRecorder; -endEncoding gives the command buffer every sub-encoder's work in the order they were made, and
 * the pass's resolves once, after the last.
 */
@implementation AliothMetalParallelRenderEncoder

+ (void)load
{
	Protocol *p = objc_getProtocol("MTLParallelRenderCommandEncoder");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLParallelRenderCommandEncoder) refused\n");
	}
}

- (instancetype)initWithAliothCommandBuffer:(AliothMetalCommandBuffer *)commandBuffer
				  descriptor:(MTLRenderPassDescriptor *)descriptor
{
	if ((self = [super init]) == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	_descriptor = [descriptor copy];
	_splitZS = alioth_new_split_zs(_descriptor);
	_recorders = [[NSMutableArray alloc] init];
	return self;
}

- (void)dealloc
{
	[_descriptor release];
	[_splitZS release];
	[_recorders release];
	[_label release];
	[super dealloc];
}

- (id)device                                  { return [_commandBuffer device]; }
- (NSString *)label                           { return _label; }
- (void)setLabel:(NSString *)label            { [_label release]; _label = [label copy]; }
- (void)pushDebugGroup:(NSString *)group      { (void)group; }
- (void)popDebugGroup                         { }
- (void)insertDebugSignpost:(NSString *)name  { (void)name; }
/* a store action the descriptor left MTLStoreActionUnknown, given now: the sub-encoders made after it take it. (2027-01-01)
 * A resolve asked for once there are sub-encoders is done by one more of them, empty, at -endEncoding. */
- (void)aliothLate:(MTLRenderPassAttachmentDescriptor *)attachment action:(MTLStoreAction)action
{
	attachment.storeAction = action;
	if ((action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve) &&
	    attachment.resolveTexture != nil && _recorders.count != 0) {
		_lateResolve = YES;
	}
}
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index
{
	if (index < 8) {
		[self aliothLate:_descriptor.colorAttachments[index] action:action];
	}
}
- (void)setDepthStoreAction:(MTLStoreAction)action    { [self aliothLate:_descriptor.depthAttachment action:action]; }
- (void)setStencilStoreAction:(MTLStoreAction)action  { _descriptor.stencilAttachment.storeAction = action; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index
{
	(void)options; (void)index;
}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options    { (void)options; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options  { (void)options; }

- (id)renderCommandEncoder
{
	MTLRenderPassDescriptor *d = [[_descriptor copy] autorelease];
	AliothMetalRecorder *recorder = [[[AliothMetalRecorder alloc] init] autorelease];
	AliothMetalRenderEncoder *encoder;

	/* (the K40's, 11-16) the samples kept between sub-encoders: no resolve in the tiles (alioth_tile_resolve_fits) */
	for (unsigned i = 0; i < 8; i++) {
		if (d.colorAttachments[i].texture != nil && d.colorAttachments[i].storeAction == MTLStoreActionMultisampleResolve) {
			d.colorAttachments[i].storeAction = MTLStoreActionStoreAndMultisampleResolve;
		}
	}
	@synchronized (self) {
		/* the first sub-encoder clears as the pass says; the later ones load what the earlier ones drew */
		if (_recorders.count != 0) {
			for (unsigned i = 0; i < 8; i++) {
				if (d.colorAttachments[i].texture != nil) {
					d.colorAttachments[i].loadAction = MTLLoadActionLoad;
				}
			}
			d.depthAttachment.loadAction = MTLLoadActionLoad;
			d.stencilAttachment.loadAction = MTLLoadActionLoad;
		}
		[_recorders addObject:recorder];
	}
	encoder = [[[AliothMetalRenderEncoder alloc] initWithAliothCommandBuffer:_commandBuffer descriptor:d
	    splitZS:_splitZS] autorelease];
	[encoder aliothSetRecorder:recorder];
	return encoder;
}

- (void)endEncoding
{
	NSUInteger n;

	if (_ended) {
		return;
	}
	/* A parallel pass still has load actions when no sub-encoder was requested. */
	if (_lateResolve || (_splitZS != nil && _recorders.count == 0)) {
		[[self renderCommandEncoder] endEncoding];
	}
	_ended = YES;
	n = _recorders.count;
	for (NSUInteger k = 0; k < n; k++) {
		AliothMetalRecorder *r = _recorders[k];

		for (id item in r->items) {
			if ([item isKindOfClass:[AliothMetalWork class]]) {
				[_commandBuffer recordWork:item];
			} else if (![item isKindOfClass:[AliothMetalBlit class]] || k + 1 == n ||
			    ((AliothMetalBlit *)item)->kind != ALIOTH_BLIT_RESOLVE) {
				/* (11-16: not every item that is not a work is a blit -- a visibility step is neither) */
				/* (a resolve once, the last sub-encoder's: an earlier one's would resolve part of the pass) */
				[_commandBuffer recordBlit:item];
			}
		}
	}
	if (_splitZS != nil) {
		alioth_record_split_finish(_commandBuffer, _splitZS, _descriptor.depthAttachment.storeAction,
		    _descriptor.stencilAttachment.storeAction);
	}
}

@end

@implementation AliothMetalBlit

- (void)dealloc
{
	[source release];
	[destination release];
	[super dealloc];
}

@end

@implementation AliothMetalFence

- (id)device                       { return device; }
- (NSString *)label                { return label; }
- (void)setLabel:(NSString *)text  { [label release]; label = [text copy]; }

- (void)dealloc
{
	[label release];
	[super dealloc];
}

@end

@implementation AliothMetalEvent

- (id)device                       { return device; }
- (NSString *)label                { return label; }
- (void)setLabel:(NSString *)text  { [label release]; label = [text copy]; }
- (id)newSharedEventHandle         { return nil; }     /* one process: see -newSharedEventWithHandle: */

- (uint64_t)signaledValue
{
	@synchronized (self) {
		return value;
	}
}

- (void)setSignaledValue:(uint64_t)v { [self aliothSignal:v]; }

/* the value set, and every listener whose value it reached told on its own queue */
- (void)aliothSignal:(uint64_t)v
{
	NSMutableArray *due = [NSMutableArray array];

	@synchronized (self) {
		value = v;
		for (NSArray *w in waiting) {
			if ([w[1] unsignedLongLongValue] <= v) {
				[due addObject:w];
			}
		}
		[waiting removeObjectsInArray:due];
	}
	for (NSArray *w in due) {
		void (^block)(id, uint64_t) = w[2];

		dispatch_async(w[0], ^{ block(self, v); });
	}
}

/* (the K40's) the queue a listener's blocks run on: its own -- or, for a nil listener, a global queue rather than an
 * exception (Metal's own MTLSharedEventListener initialisers answer nil on this port; alioth_listener_fix) */
static dispatch_queue_t
alioth_listener_queue(id listener)
{
	dispatch_queue_t queue = [listener respondsToSelector:@selector(dispatchQueue)] ? [listener dispatchQueue] : nil;

	return queue != nil ? queue : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
}

- (void)notifyListener:(id)listener atValue:(uint64_t)v block:(void (^)(id, uint64_t))block
{
	dispatch_queue_t queue = alioth_listener_queue(listener);
	uint64_t now;

	if (block == nil) {
		return;
	}
	@synchronized (self) {
		now = value;
		if (now < v) {
			id copied = [block copy];

			[waiting addObject:@[ (id)queue, @(v), copied ]];
			[copied release];
			return;
		}
	}
	dispatch_async(queue, ^{ block(self, now); });
}

- (void)dealloc
{
	[label release];
	[waiting release];
	[super dealloc];
}

@end

@implementation AliothMetalSignal

- (void)dealloc
{
	[event release];
	[super dealloc];
}

@end

@implementation AliothMetalQuery

- (void)dealloc
{
	/* (one whose results were never read: a buffer that failed or was never committed) */
	if (query != NULL && mesa.query_destroy != NULL) {
		mesa.query_destroy(query);
	}
	[buffer release];
	[super dealloc];
}

@end

@implementation AliothMetalHeap

- (id)device                       { return device; }
- (NSString *)label                { return label; }
- (void)setLabel:(NSString *)text  { [label release]; label = [text copy]; }
- (NSUInteger)storageMode          { return storageMode; }
- (NSUInteger)cpuCacheMode         { return cpuCacheMode; }
- (NSUInteger)hazardTrackingMode   { return hazardTrackingMode; }
- (NSUInteger)resourceOptions
{
	return (storageMode << MTLResourceStorageModeShift) | (cpuCacheMode << MTLResourceCPUCacheModeShift) |
	    (hazardTrackingMode << MTLResourceHazardTrackingModeShift);
}
- (NSUInteger)size                 { return size; }
- (NSUInteger)type                 { return type; }
/*
 * (2026-12-10, W10 P7.1) HONEST CAPS, heaps. With metal_honest_caps=1 a heap counts what its resources hold NOW (`live`,
 * in Metal's own measure: -heapBufferSizeAndAlignWithLength:options: and -heapTextureSizeAndAlignWithDescriptor:,
 * given back when the resource goes) and refuses a resource that does not fit, Metal's nil -- where `used` only grew
 * and nothing was ever refused. -currentAllocatedSize is that count too: no memory is set aside for a heap here, each
 * resource is an allocation of its own. Each resource answers -heap. Off: as before.
 */
- (NSUInteger)usedSize
{
	return alioth_honest_caps() ? (NSUInteger)__atomic_load_n(&live, __ATOMIC_RELAXED) : MIN(used, size);
}
- (NSUInteger)currentAllocatedSize
{
	return alioth_honest_caps() ? (NSUInteger)__atomic_load_n(&live, __ATOMIC_RELAXED) : size;
}

- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
	(void)alignment;
	if (alioth_honest_caps()) {
		uint64_t now = __atomic_load_n(&live, __ATOMIC_RELAXED);

		return size > now ? size - (NSUInteger)now : 0;
	}
	return size > used ? size - used : 0;
}

- (void)aliothGiveBack:(uint64_t)bytes
{
	__atomic_fetch_sub(&live, bytes, __ATOMIC_RELAXED);
}

/* (W10 P7.1, metal_honest_caps=1) room for `bytes`? NO: Metal's nil, said once */
- (BOOL)aliothFits:(uint64_t)bytes
{
	uint64_t now = __atomic_load_n(&live, __ATOMIC_RELAXED);

	if (now + bytes > size) {
		RW_ONCE("metal_honest_caps=1: a heap of %lu bytes holding %llu has no room for %llu more: nil, as Metal\n",
			(unsigned long)size, (unsigned long long)now, (unsigned long long)bytes);
		return NO;
	}
	return YES;
}

- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options
{
	HM_SCOPE(HM_BUFFER);
	BOOL honest = alioth_honest_caps();
	uint64_t bytes = honest ? [device heapBufferSizeAndAlignWithLength:length options:options].size : length;

	if (honest && ![self aliothFits:bytes]) {
		return nil;
	}
	id buffer = [device newBufferWithLength:length options:options];

	if (buffer != nil) {
		used += length;
		if (honest) {
			__atomic_fetch_add(&live, bytes, __ATOMIC_RELAXED);
			[buffer aliothSetHeap:self bytes:bytes];
		}
	}
	return buffer;
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	HM_SCOPE(HM_TEXTURE);
	BOOL honest = alioth_honest_caps();
	uint64_t bytes = [device heapTextureSizeAndAlignWithDescriptor:descriptor].size;

	if (honest && ![self aliothFits:bytes]) {
		return nil;
	}
	id texture = [device newTextureWithDescriptor:descriptor];

	if (texture != nil) {
		used += bytes;
		if (honest) {
			__atomic_fetch_add(&live, bytes, __ATOMIC_RELAXED);
			[texture aliothSetHeap:self bytes:bytes];
		}
	}
	return texture;
}

/* placement at an offset is the one thing a heap of separate allocations cannot do: nil, Metal's own failure */
- (id)newBufferWithLength:(NSUInteger)length options:(NSUInteger)options offset:(NSUInteger)offset
{
	(void)length; (void)options; (void)offset;
	RW_ONCE("a resource placed at an offset of a heap; this driver's heaps are separate allocations: nil\n");
	return nil;
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset
{
	(void)descriptor; (void)offset;
	RW_ONCE("a resource placed at an offset of a heap; this driver's heaps are separate allocations: nil\n");
	return nil;
}

- (NSUInteger)setPurgeableState:(NSUInteger)state
{
	(void)state;
	return MTLPurgeableStateNonVolatile;    /* nothing here is volatile (-aliothPurgedNote) */
}

- (void)dealloc
{
	[label release];
	[super dealloc];
}

@end

@implementation AliothMetalBlitEncoder {
	AliothMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder's life */
}

- (instancetype)initWithAliothCommandBuffer:(AliothMetalCommandBuffer *)commandBuffer
{
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	return self;
}

- (id)device { return [_commandBuffer device]; }

/* a record, handed to the command buffer (which keeps the order) */
- (AliothMetalBlit *)record:(int)kind from:(id)source to:(id)destination
{
	AliothMetalBlit *b = [[AliothMetalBlit alloc] init];

	b->kind = kind;
	b->source = [source retain];
	b->destination = [destination retain];
	[_commandBuffer recordBlit:b];
	[b release];
	/* (2026-12-23, metal_draw_trace=N) its line, while a frame is said */
	if (__builtin_expect(alioth_trace_live, 0)) {
		alioth_trace_blit(kind, source, destination, _commandBuffer);
	}
	return b;       /* (the command buffer holds it) */
}

- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value
{
	AliothMetalBlit *b = [self record:ALIOTH_BLIT_FILL from:nil to:buffer];

	b->destinationOffset = range.location;
	b->length = range.length;
	b->value = value;
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)sourceOffset toBuffer:(id)destination
     destinationOffset:(NSUInteger)destinationOffset size:(NSUInteger)size
{
	AliothMetalBlit *b = [self record:ALIOTH_BLIT_BUFFER_TO_BUFFER from:source to:destination];

	b->sourceOffset = sourceOffset;
	b->destinationOffset = destinationOffset;
	b->length = size;
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)stride
   sourceBytesPerImage:(NSUInteger)image sourceSize:(MTLSize)size toTexture:(id)texture
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
{
	AliothMetalBlit *b = [self record:ALIOTH_BLIT_BUFFER_TO_TEXTURE from:source to:texture];

	b->sourceOffset = offset;
	b->sourceBytesPerRow = stride;
	b->sourceBytesPerImage = image;
	b->size = size;
	b->destinationSlice = slice;
	b->destinationLevel = level;
	b->destinationOrigin = origin;
}

- (void)copyFromBuffer:(id)source sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)stride
   sourceBytesPerImage:(NSUInteger)image sourceSize:(MTLSize)size toTexture:(id)texture
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
	       options:(NSUInteger)options
{
	AliothMetalBlit *b = [self record:ALIOTH_BLIT_BUFFER_TO_TEXTURE from:source to:texture];

	b->sourceOffset = offset;
	b->sourceBytesPerRow = stride;
	b->sourceBytesPerImage = image;
	b->size = size;
	b->destinationSlice = slice;
	b->destinationLevel = level;
	b->destinationOrigin = origin;
	/* (2026-12-23) depth or stencil of a combined format: which aspect, kept for metal_ds_blit=1
	 * (alioth_ds_blit_on); the other options (a PVRTC row-linear and the like) mean nothing here */
	b->options = options;
}

- (void)copyFromTexture:(id)texture sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
	   sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id)buffer
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)stride
destinationBytesPerImage:(NSUInteger)image
{
	AliothMetalBlit *b = [self record:ALIOTH_BLIT_TEXTURE_TO_BUFFER from:texture to:buffer];

	b->sourceSlice = slice;
	b->sourceLevel = level;
	b->sourceOrigin = origin;
	b->size = size;
	b->destinationOffset = offset;
	b->destinationBytesPerRow = stride;
	b->destinationBytesPerImage = image;
}

- (void)copyFromTexture:(id)texture sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
	   sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id)buffer
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)stride
destinationBytesPerImage:(NSUInteger)image options:(NSUInteger)options
{
	AliothMetalBlit *b = [self record:ALIOTH_BLIT_TEXTURE_TO_BUFFER from:texture to:buffer];

	b->sourceSlice = slice;
	b->sourceLevel = level;
	b->sourceOrigin = origin;
	b->size = size;
	b->destinationOffset = offset;
	b->destinationBytesPerRow = stride;
	b->destinationBytesPerImage = image;
	b->options = options;   /* (2026-12-23: the aspect, for metal_ds_blit=1, as the copy into a texture above) */
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	   sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)size toTexture:(id)destination
       destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
{
	AliothMetalBlit *b = [self record:ALIOTH_BLIT_TEXTURE_TO_TEXTURE from:source to:destination];

	b->sourceSlice = sourceSlice;
	b->sourceLevel = sourceLevel;
	b->sourceOrigin = sourceOrigin;
	b->size = size;
	b->destinationSlice = destinationSlice;
	b->destinationLevel = destinationLevel;
	b->destinationOrigin = destinationOrigin;
}

- (void)copyFromTexture:(id)source sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
	      toTexture:(id)destination destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel sliceCount:(NSUInteger)slices levelCount:(NSUInteger)levels
{
	for (NSUInteger l = 0; l < levels; l++) {
		NSUInteger w = MAX([(id<MTLTexture>)source width] >> (sourceLevel + l), 1),
		    h = MAX([(id<MTLTexture>)source height] >> (sourceLevel + l), 1);

		for (NSUInteger s = 0; s < slices; s++) {
			[self copyFromTexture:source sourceSlice:sourceSlice + s sourceLevel:sourceLevel + l
				 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toTexture:destination
			     destinationSlice:destinationSlice + s destinationLevel:destinationLevel + l
			    destinationOrigin:MTLOriginMake(0, 0, 0)];
		}
	}
}

- (void)copyFromTexture:(id)source toTexture:(id)destination
{
	[self copyFromTexture:source sourceSlice:0 sourceLevel:0 toTexture:destination destinationSlice:0
	     destinationLevel:0 sliceCount:MAX([(id<MTLTexture>)source arrayLength], 1)
	   levelCount:MIN([(id<MTLTexture>)source mipmapLevelCount], [(id<MTLTexture>)destination mipmapLevelCount])];
}

- (void)generateMipmapsForTexture:(id)texture
{
	[self record:ALIOTH_BLIT_MIPMAPS from:nil to:texture];
}

/* what a blit encoder may also be asked, with nothing to do on memory both sides see alike */
- (void)synchronizeResource:(id)resource { (void)resource; }
- (void)synchronizeTexture:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)texture; (void)slice; (void)level;
}
- (void)optimizeContentsForGPUAccess:(id)texture { (void)texture; }
- (void)optimizeContentsForGPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)texture; (void)slice; (void)level;
}
- (void)optimizeContentsForCPUAccess:(id)texture { (void)texture; }
- (void)optimizeContentsForCPUAccess:(id)texture slice:(NSUInteger)slice level:(NSUInteger)level
{
	(void)texture; (void)slice; (void)level;
}
- (void)updateFence:(id)fence  { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }
/* (2026-12-10, W10 P7.1) as the render encoder's: counted, said once, failing the buffer with metal_strict=1 */
- (void)aliothRefused:(unsigned)feature call:(SEL)call what:(const char *)what
{
	if (alioth_refused(feature, self, call, what)) {
		alioth_refusal_record(_commandBuffer, feature, self, call);
	}
}
- (void)resetCommandsInBuffer:(id)buffer withRange:(NSRange)range
{
	(void)buffer; (void)range;
	[self aliothRefused:RF_ICB call:_cmd what:"indirect command buffers are not implemented; a blit encoder's reset "
		"of one does nothing"];
}
- (void)copyIndirectCommandBuffer:(id)source sourceRange:(NSRange)range destination:(id)destination
		 destinationIndex:(NSUInteger)index
{
	(void)source; (void)range; (void)destination; (void)index;
	[self aliothRefused:RF_ICB call:_cmd what:"indirect command buffers are not implemented; a blit encoder's copy "
		"of one does nothing"];
}
- (void)optimizeIndirectCommandBuffer:(id)buffer withRange:(NSRange)range
{
	(void)buffer; (void)range;
	[self aliothRefused:RF_ICB call:_cmd what:"indirect command buffers are not implemented; nothing is optimized"];
}
- (void)sampleCountersInBuffer:(id)buffer atSampleIndex:(NSUInteger)index withBarrier:(BOOL)barrier
{
	(void)buffer; (void)index; (void)barrier;
	[self aliothRefused:RF_COUNTERS call:_cmd what:"the device has no counter sets; nothing is sampled"];
}
- (void)resolveCounters:(id)buffer inRange:(NSRange)range destinationBuffer:(id)destination
      destinationOffset:(NSUInteger)offset
{
	(void)buffer; (void)range; (void)destination; (void)offset;
}

- (void)endEncoding
{
	[super endEncoding];
}

@end

@implementation AliothMetalComputeEncoder {
	AliothMetalCommandBuffer *_commandBuffer;   /* not retained: it owns the encoder's life */
	AliothMetalComputePipeline *_pipeline;
	id _buffers[RW_MAX_BUFFERS];
	NSUInteger _offsets[RW_MAX_BUFFERS];
	id _textures[RW_MAX_BUFFERS];
	id _samplers[RW_MAX_BUFFERS];
	unsigned _highest, _highestTexture, _highestSampler;
	unsigned _threadgroupBytes[8];  /* (the K40's) -setThreadgroupMemoryLength: by index (11-18: up to 8, as the library) */
}

- (instancetype)initWithAliothCommandBuffer:(AliothMetalCommandBuffer *)commandBuffer
{
	/* the initialiser IOGPUMetalCommandEncoder sends to super (0x1ec171d14 -> 0x181a1ee6c) */
	self = [super initWithCommandBuffer:commandBuffer];
	if (self == nil) {
		return nil;
	}
	_commandBuffer = commandBuffer;
	return self;
}

- (id)device { return [_commandBuffer device]; }

/* (the K40's) retained, as Metal's encoder does: a pipeline made in the call that sets it (ARC releases it after the
 * statement) is still there at the dispatch */
- (void)setComputePipelineState:(id)state
{
	if (state != _pipeline) {
		[_pipeline release];
		_pipeline = [state retain];
	}
}

- (void)dealloc
{
	[_pipeline release];
	for (unsigned i = 0; i < RW_MAX_BUFFERS; i++) {        /* (12-09: kept, alioth_bind_slot) */
		[_buffers[i] release];
		[_textures[i] release];
		[_samplers[i] release];
	}
	[super dealloc];
}

- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("buffer index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	/* The offset is RECORDED and judged at the dispatch, as the render encoder's is.
	 * An argument buffer is bound through this call with an offset of its own -- which
	 * encoding in that buffer to read -- and a plain buffer argument with one is an
	 * application packing several blocks into an allocation, which is served: the
	 * library takes a `constant` binding at any offset (uploading the block when the
	 * GPU cannot fetch from that offset) and refuses a `device` one the GPU cannot
	 * fetch from, by name, where the shader's own address space is in hand. */
	alioth_bind_slot(&_buffers[index], buffer);
	_offsets[index] = offset;
	if (index + 1 > _highest) {
		_highest = (unsigned)index + 1;
	}
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("texture index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	alioth_bind_slot(&_textures[index], texture);
	if (index + 1 > _highestTexture) {
		_highestTexture = (unsigned)index + 1;
	}
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("sampler index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	alioth_bind_slot(&_samplers[index], sampler);
	if (index + 1 > _highestSampler) {
		_highestSampler = (unsigned)index + 1;
	}
}

/* Metal lets a binding narrow the sampler's lod range. The compiler library takes the range
 * when the sampler is made, so a binding with a range of its own gets a sampler made for that
 * range (the K40's, 11-16: -aliothWithLodMin:max:). Until then the range was said once -- and
 * the saying set the encoder's one refusal flag, so every later dispatch of the encoder was
 * dropped. */
- (void)setSamplerState:(id)sampler
	    lodMinClamp:(float)lodMin
	    lodMaxClamp:(float)lodMax
		atIndex:(NSUInteger)index
{
	if ([sampler isKindOfClass:[AliothMetalSampler class]]) {
		sampler = [(AliothMetalSampler *)sampler aliothWithLodMin:lodMin max:lodMax];
	}
	[self setSamplerState:sampler atIndex:index];
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] atIndex:range.location + i];
	}
}

/* Metal's own shorthand for small constant data; it is a buffer here, because that is what
 * the shader's binding is. */
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
	NSUInteger offset = 0;
	id buffer = [_commandBuffer aliothUpload:bytes length:length offset:&offset];

	if (buffer != nil) {
		[self setBuffer:buffer offset:offset atIndex:index];
	}
}

/* a dispatch's work from what is bound now, its grid left to the caller; nil (said) when it is dropped */
- (AliothMetalWork *)aliothDispatchWork:(MTLSize)size
{
	AliothMetalWork *work;

	if (_pipeline == nil) {
		rw_print("this dispatch has no pipeline state and is dropped\n");
		return nil;
	}
	work = [[[AliothMetalWork alloc] init] autorelease];
	work->pipeline = _pipeline;
	work->count = _highest;
	work->textureCount = _highestTexture;
	work->samplerCount = _highestSampler;
	for (unsigned i = 0; i < _highest; i++) {
		work->buffers[i] = _buffers[i];
		work->bufferOffsets[i] = (size_t)_offsets[i];
	}
	for (unsigned i = 0; i < _highestTexture; i++) {
		work->textures[i] = _textures[i];
	}
	for (unsigned i = 0; i < _highestSampler; i++) {
		work->samplers[i] = _samplers[i];
	}
	work->size[0] = (unsigned)size.width;
	work->size[1] = (unsigned)size.height;
	work->size[2] = (unsigned)size.depth;
	memcpy(work->threadgroupBytes, _threadgroupBytes, sizeof(_threadgroupBytes));
	return work;
}

/* (2026-12-23, metal_draw_trace=N) a dispatch's line, while a frame is said: its kernel, its grid (`how`: threadgroups
 * or threads; an indirect one's from its buffer), the textures it is given */
- (void)aliothTraceDispatch:(const char *)how grid:(MTLSize)grid size:(MTLSize)size indirect:(id)indirect
{
	char line[1400];
	size_t used = 0;
	const struct alioth_trace_pipe *p = [_pipeline respondsToSelector:@selector(aliothTrace)] ?
	    [_pipeline aliothTrace] : NULL;

	__atomic_add_fetch(&alioth_trace.dispatches, 1, __ATOMIC_RELAXED);
	alioth_census_add(line, sizeof(line), &used, "compute (command buffer #%06x): kernel %s pipeline #%06x",
	    alioth_trace_id(_commandBuffer), p != NULL ? p->stage[0] : "?", alioth_trace_id(_pipeline));
	if (indirect != nil) {
		alioth_census_add(line, sizeof(line), &used, " threadgroups from buffer #%06x",
		    alioth_trace_id(indirect));
	} else {
		alioth_census_add(line, sizeof(line), &used, " %s %lux%lux%lu", how, (unsigned long)grid.width,
		    (unsigned long)grid.height, (unsigned long)grid.depth);
	}
	alioth_census_add(line, sizeof(line), &used, " of %lux%lux%lu", (unsigned long)size.width,
	    (unsigned long)size.height, (unsigned long)size.depth);
	for (unsigned i = 0; i < _highestTexture && i < RW_MAX_BUFFERS; i++) {
		if (_textures[i] != nil) {
			alioth_census_add(line, sizeof(line), &used, "; texture [%u] ", i);
			alioth_trace_texture(line, sizeof(line), &used, _textures[i]);
		}
	}
	alioth_trace_say(NO, "%s", line);
}

/* (the K40's) An indirect dispatch: its grid is three words a kernel may have written earlier in this command buffer,
 * so they are read at -commit, after the GPU's writes to that buffer (-aliothWaitForWrites:), as an indirect draw's
 * are. It was dropped with a sentence until 11-09. */
- (void)dispatchThreadgroupsWithIndirectBuffer:(id)buffer
			  indirectBufferOffset:(NSUInteger)offset
			 threadsPerThreadgroup:(MTLSize)size
{
	AliothMetalWork *work;

	if (buffer == nil) {
		rw_print("an indirect dispatch with no indirect buffer is dropped\n");
		return;
	}
	if ((work = [self aliothDispatchWork:size]) == nil) {
		return;
	}
	if (__builtin_expect(alioth_trace_live, 0)) {   /* (2026-12-23, metal_draw_trace=N) */
		[self aliothTraceDispatch:"threadgroups" grid:size size:size indirect:buffer];
	}
	work->indirectBuffer = buffer;
	work->indirectOffset = offset;
	[_commandBuffer recordWork:work];
}

- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)size
{
	AliothMetalWork *work = [self aliothDispatchWork:size];

	if (work == nil) {
		return;
	}
	if (__builtin_expect(alioth_trace_live, 0)) {   /* (2026-12-23, metal_draw_trace=N) */
		[self aliothTraceDispatch:"threadgroups" grid:groups size:size indirect:nil];
	}
	work->groups[0] = (unsigned)groups.width;
	work->groups[1] = (unsigned)groups.height;
	work->groups[2] = (unsigned)groups.depth;
	[_commandBuffer recordWork:work];
}

/* Metal counts threads here and threadgroups above; the division is Metal's own, and a
 * grid that does not divide evenly is refused rather than rounded, because rounding runs
 * threads the application did not ask for. */
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)size
{
	MTLSize groups;

	if (threads.width == 0 || threads.height == 0 || threads.depth == 0) {
		return;         /* no threads: Metal runs nothing */
	}
	if (size.width != 0 && size.height != 0 && size.depth != 0 &&
	    (threads.width % size.width != 0 || threads.height % size.height != 0 || threads.depth % size.depth != 0)) {
		/*
		 * (the K40's, 11-17) NON-UNIFORM THREADGROUPS, which Metal gives every GPU this API runs on: the groups at
		 * the grid's far edges are smaller. Run as a launch per region -- in each dimension the whole groups, then
		 * one group as wide as what is left over -- up to 8 for a 3D grid, each a work of its own whose
		 * thread_position_in_grid starts at the region's first thread (rwa_dispatch_base). Each launch's groups
		 * are whole, so barriers see every thread of a group, and threads_per_threadgroup is the edge group's own
		 * size, as on Apple's. Until 11-17 such a dispatch was dropped with a sentence. A kernel that reads the
		 * grid's shape in threadgroups (threadgroup_position_in_grid, threadgroups_per_grid, threads_per_grid)
		 * gets the whole grid's from every piece's kernel inputs (rwa_dispatch_grid: gridThreads / gridSize,
		 * 11-17 evening); with a library older than that it is still dropped, with why.
		 */
		struct rwa_compute *compute = [_pipeline respondsToSelector:@selector(compute)] ? [_pipeline compute] : NULL;

		if (_pipeline == nil || mesa.dispatch_base == NULL || mesa.compute_grid_split_ok == NULL || compute == NULL ||
		    !mesa.compute_grid_split_ok(compute)) {
			RW_ONCE("%lux%lux%lu threads do not divide into groups of %lux%lux%lu: %s; dropped\n",
			        (unsigned long)threads.width, (unsigned long)threads.height, (unsigned long)threads.depth,
			        (unsigned long)size.width, (unsigned long)size.height, (unsigned long)size.depth,
			        mesa.dispatch_base == NULL ? "the compiler library is older than non-uniform grids" :
			        "its kernel reads threadgroup_position_in_grid, threadgroups_per_grid or threads_per_grid, "
			        "which a piece of the grid would get wrong");
			return;
		}
		/* (2026-12-23, metal_draw_trace=N) the whole grid's line, before it is cut in pieces (a grid that
		 * divides says its threadgroups' line, below) */
		if (__builtin_expect(alioth_trace_live, 0)) {
			[self aliothTraceDispatch:"threads" grid:threads size:size indirect:nil];
		}
		const NSUInteger t[3] = { threads.width, threads.height, threads.depth };
		const NSUInteger s[3] = { size.width, size.height, size.depth };
		/* per dimension: [0] the whole groups (count, width, first thread), [1] the edge group */
		NSUInteger count[3][2], width[3][2], first[3][2];
		unsigned parts[3];

		for (unsigned d = 0; d < 3; d++) {
			NSUInteger whole = t[d] / s[d], left = t[d] % s[d];

			parts[d] = 0;
			if (whole != 0) {
				count[d][parts[d]] = whole, width[d][parts[d]] = s[d], first[d][parts[d]] = 0, parts[d]++;
			}
			if (left != 0) {
				count[d][parts[d]] = 1, width[d][parts[d]] = left, first[d][parts[d]] = whole * s[d], parts[d]++;
			}
		}
		for (unsigned z = 0; z < parts[2]; z++) {
			for (unsigned y = 0; y < parts[1]; y++) {
				for (unsigned x = 0; x < parts[0]; x++) {
					AliothMetalWork *work = [self aliothDispatchWork:MTLSizeMake(width[0][x], width[1][y],
												width[2][z])];

					if (work == nil) {
						return;
					}
					work->groups[0] = (unsigned)count[0][x];
					work->groups[1] = (unsigned)count[1][y];
					work->groups[2] = (unsigned)count[2][z];
					work->gridBase[0] = (unsigned)first[0][x];
					work->gridBase[1] = (unsigned)first[1][y];
					work->gridBase[2] = (unsigned)first[2][z];
					for (unsigned d = 0; d < 3; d++) {
						work->gridThreads[d] = (unsigned)t[d];
						work->gridSize[d] = (unsigned)s[d];
					}
					[_commandBuffer recordWork:work];
				}
			}
		}
		return;
	}
	if (size.width == 0 || size.height == 0 || size.depth == 0) {
		rw_print("a threadgroup of %lux%lux%lu threads has no threads in it; the dispatch is dropped\n",
		         (unsigned long)size.width, (unsigned long)size.height, (unsigned long)size.depth);
		return;
	}
	groups.width = threads.width / size.width;
	groups.height = threads.height / size.height;
	groups.depth = threads.depth / size.depth;
	[self dispatchThreadgroups:groups threadsPerThreadgroup:size];
}

/* (12-10, W10 P4.3) residency is nothing to arrange here (the render encoder's -useResource: says why); with
 * metal_nocopy=1 a mirror it names is filled for the command buffer and, for MTLResourceUsageWrite, copied back */
- (void)useResource:(id)resource usage:(NSUInteger)usage
{
	[_commandBuffer aliothMirrorUse:resource usage:usage];
}
- (void)useResources:(const id *)resources count:(NSUInteger)count usage:(NSUInteger)usage
{
	for (NSUInteger i = 0; resources != NULL && i < count; i++) {
		[_commandBuffer aliothMirrorUse:resources[i] usage:usage];
	}
}
- (void)memoryBarrierWithScope:(NSUInteger)scope { (void)scope; }
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
	/* (the K40's) carried to the dispatch (rwa_compute_set_threadgroup_bytes_at) -- (11-18) indices 0 to 7, the
	 * buffers the compiler library lays out after a kernel's own threadgroup memory; another index is said once */
	if (index < sizeof(_threadgroupBytes) / sizeof(_threadgroupBytes[0])) {
		_threadgroupBytes[index] = (unsigned)MIN(length, (NSUInteger)UINT32_MAX);
	} else {
		RW_ONCE("threadgroup memory at index %lu is not given: the compiler library places indices 0 to 7\n",
			(unsigned long)index);
	}
}

/*
 * THE REST OF WHAT <MTLComputeCommandEncoder> AND <MTLComputeCommandEncoderSPI> REQUIRE:
 * 20 methods that had no answer in this chain, each of which was an abort waiting for the
 * first daemon to encode a kernel. Counted by tools/metal/owes.py off the cache, because
 * MTLComputeCommandEncoderSPI is declared in AGXMetalA11.bundle and is in no process here.
 */

/* Served, by forwarding to the singular form -- which is where this driver's refusal of a
 * non-zero buffer offset already lives, so a plural bind inherits it instead of slipping
 * past it. */
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	if (index >= RW_MAX_BUFFERS) {
		rw_print("buffer index %lu is past this driver's %d\n",
		         (unsigned long)index, RW_MAX_BUFFERS);
		return;
	}
	/* Metal's rule is that this moves a buffer that is already bound at that index, so
	 * with nothing bound there is nothing to move -- and binding nil here would add an
	 * empty slot to the dispatch's count and make it complain about a buffer nobody
	 * asked for. */
	if (_buffers[index] != nil) {
		[self setBuffer:_buffers[index] offset:offset atIndex:index];
	}
}
- (void)setBuffers:(const id *)buffers
	   offsets:(const NSUInteger *)offsets
	 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
	}
}
- (void)setSamplerStates:(const id *)samplers
	    lodMinClamps:(const float *)lodMin
	    lodMaxClamps:(const float *)lodMax
	       withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] lodMinClamp:lodMin[i]
			  lodMaxClamp:lodMax[i] atIndex:range.location + i];
	}
}

/* Served by construction: one ring, one submission per command buffer, in commit order, so
 * the ordering a barrier or a fence asks for is the only ordering there is. Residency is
 * the same answer as on the render encoder: every allocation is resident for its lifetime. */
- (void)memoryBarrierWithResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
}
- (void)updateFence:(id)fence  { (void)fence; }
- (void)waitForFence:(id)fence { (void)fence; }
- (void)useHeap:(id)heap       { (void)heap; }
- (void)useHeaps:(const id *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
/* (2026-12-10, W10 P7.1) a refused feature: counted, said once with the call, and with metal_strict=1 recorded so the
 * command buffer fails there (the render encoder's -aliothRefused:call:what: says the rest) */
- (void)aliothRefused:(unsigned)feature call:(SEL)call what:(const char *)what
{
	if (alioth_refused(feature, self, call, what)) {
		alioth_refusal_record(_commandBuffer, feature, self, call);
	}
}
- (void)sampleCountersInBuffer:(id)buffer
		  atSampleIndex:(NSUInteger)index
		    withBarrier:(BOOL)barrier
{
	(void)buffer; (void)index; (void)barrier;   /* the device has no counter sets */
	[self aliothRefused:RF_COUNTERS call:_cmd what:"the device has no counter sets; nothing is sampled"];
}

/* Declined: there is no debug information for a kernel of ours. nil is what Metal's own
 * driver returns when a pipeline was not built with it, so the caller has this path. */
- (id)newKernelDebugInfo { return nil; }

/* Declined, and each says its name once: a command that vanishes without a word is the worst
 * outcome available, hence the line. */
- (void)executeCommandsInBuffer:(id)buffer withRange:(NSRange)range
{
	(void)buffer; (void)range;
	[self aliothRefused:RF_ICB call:_cmd what:"indirect command buffers are not implemented; the commands in this "
		"one are not executed"];
}
- (void)executeCommandsInBuffer:(id)buffer
		 indirectBuffer:(id)indirectBuffer
	   indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)indirectBuffer; (void)offset;
	[self aliothRefused:RF_ICB call:_cmd what:"indirect command buffers are not implemented; the commands in this "
		"one are not executed"];
}
/* The stage-in region is for a kernel whose arguments arrive as [[stage_in]] -- the
 * non-uniform-grid feature. Nothing in the AIR this driver compiles declares one. */
- (void)aliothNoStageIn
{
	RW_ONCE("a kernel stage-in region is not implemented; the dispatch "
		"covers the whole grid it was given\n");
}
- (void)setStageInRegion:(MTLRegion)region
{
	(void)region;
	[self aliothNoStageIn];
}
- (void)setStageInRegionWithIndirectBuffer:(id)buffer
		      indirectBufferOffset:(NSUInteger)offset
{
	(void)buffer; (void)offset;
	[self aliothNoStageIn];
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height
{
	if (width != 0 && height != 0) {
		[self aliothRefused:RF_TILE call:_cmd what:"imageblocks are not implemented; this kernel's imageblock size "
			"is ignored"];
	}
}
/* An entry for this exists in _MTLCommandEncoder and it is one of Apple's abstract ones
 * (tools/metal/protometh.py --verdicts), so inheriting it is an abort rather than a
 * default. It is a hint about how the hardware packs threadgroups together; the compiler
 * library decides that for itself and there is nothing here to turn off. */
- (void)setThreadgroupPackingDisabled:(BOOL)disabled { (void)disabled; }

- (void)aliothNoFunctionTables:(SEL)call
{
	[self aliothRefused:RF_FUNCTION_TABLES call:call what:"visible and intersection function tables are not "
		"implemented; this binding is dropped"];
}
- (void)setVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setVisibleFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index
{
	(void)table; (void)index;
	[self aliothNoFunctionTables:_cmd];
}
- (void)setIntersectionFunctionTables:(const id *)tables withBufferRange:(NSRange)range
{
	(void)tables; (void)range;
	[self aliothNoFunctionTables:_cmd];
}

/* The same as the render encoder's, for the same measured reason: the superclass retains the
 * command buffer in the initialiser and releases it only here, and its -dealloc aborts on an
 * encoder released without this. Nothing has deallocated a compute encoder of ours on the
 * phone yet -- the one that aborted 43 times was the render one, out of warmup_shaders -- so
 * this half is the same fix made before it is measured, not after. */
- (void)endEncoding
{
	[super endEncoding];
}

@end

/*
 * ---------------------------------------------------------------------------------------
 * MTLArgumentEncoder, which on this driver is a RECORDER and not a writer.
 *
 * Metal's encoder writes one 8-byte handle per member into a plain buffer, and those
 * handles are an Apple GPU's descriptors: a Gallium driver, which binds by index, cannot
 * read them. It also does not need to -- the AIR frontend resolves every member of every
 * set to a binding while translating (docs/air.md 8.2) -- so each -setBuffer:atIndex:
 * here RECORDS (resource, Metal id) against (the destination buffer, the destination
 * offset) in the compiler library, and the draw binds every member the pipeline's shaders
 * declare from those records. The buffer's contents are never read, and an argument
 * buffer the application filled by any other means is REFUSED BY NAME at the draw.
 *
 * Two things are deliberate about this object:
 *
 *   - IT HOLDS NO RECORDS ITSELF. Its state is (buffer, offset), and the records live
 *     with the destination buffer in the library, because that is what Metal's own object
 *     model allows: one buffer holds several encodings at several offsets, each reused
 *     across many draws, and an application may release the encoder and go on drawing
 *     with what it encoded.
 *   - -setArgumentBuffer:offset: DOES NOT CLEAR the encoding at that offset, which is
 *     Metal's behaviour: the bytes an earlier encoding wrote there are still there, so a
 *     second encoding that sets three of five members leaves the other two as they were.
 *
 * The layout comes from the module (`air.indirect_buffer`), so `encodedLength` and
 * `alignment` are Apple's own numbers -- 8 bytes per member the set declares and 8 --
 * which matters because the application allocates its buffer from them and then encodes
 * at multiples of them.
 */
@implementation AliothMetalArgumentEncoder {
	AliothMetalDevice *_owner;         /* not retained: the device owns everything here */
	NSString *_label;
	struct rwa_argbuf_layout _layout;
	BOOL _fromModule;                   /* the layout came from a shader, not descriptors */
	AliothMetalBuffer *_destination;   /* what -setArgumentBuffer:offset: named */
	NSUInteger _offset;
	BOOL _complained;
}

/* Conformance declared at runtime, as the device's MTLDeviceSPI is and for the same
 * reason: an application (or Metal's own validation) may ask conformsToProtocol: before
 * it sends anything, and the protocol is only in the process once Metal is. Every method
 * it requires is answered below -- some of them by declining out loud, which is an answer
 * and not an absence. */
+ (void)load
{
	Protocol *p = objc_getProtocol("MTLArgumentEncoder");

	if (p != NULL && !class_conformsToProtocol(self, p) && !class_addProtocol(self, p)) {
		rw_print("class_addProtocol(MTLArgumentEncoder) refused\n");
	}
}

- (instancetype)initWithAliothDevice:(AliothMetalDevice *)device
			       layout:(const struct rwa_argbuf_layout *)layout
			   fromModule:(BOOL)fromModule
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_owner = device;
	_layout = *layout;
	_fromModule = fromModule;
	return self;
}

- (void)dealloc
{
	[_label release];
	[_destination release];
	[super dealloc];
}

- (id)device       { return _owner; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
	[_label release];
	_label = [label copy];
}

/* The two numbers an application allocates from, and they are the module's own: 8 bytes
 * per member the set declares, used by this shader or not (air_metal.h). A length of ours
 * that was too small would have the application overlapping its own encodings. */
- (NSUInteger)encodedLength { return _layout.encoded_length; }
- (NSUInteger)alignment     { return _layout.alignment; }

/* Not part of MTLArgumentEncoder: what this encoder is for, so a test can read back the
 * mapping between Metal's [[id(n)]] and the index the GPU is programmed with instead of
 * trusting it. Metal's own pipeline reflection would report the same thing. */
- (NSUInteger)aliothMemberCount { return _layout.member_count; }
- (NSUInteger)aliothMetalIndex  { return _layout.metal_index; }
- (BOOL)aliothMember:(NSUInteger)i id:(NSUInteger *)mid kind:(NSUInteger *)kind
		index:(NSUInteger *)index
{
	if (i >= _layout.member_count) {
		return NO;
	}
	if (mid != NULL) {
		*mid = _layout.members[i].id;
	}
	if (kind != NULL) {
		*kind = _layout.members[i].kind;
	}
	if (index != NULL) {
		*index = _layout.members[i].index;
	}
	return YES;
}

/*
 * The destination. Metal checks the offset against the buffer's length and the encoder's
 * alignment, and so does this -- an application that encodes at an unaligned offset has
 * allocated its buffer from something other than -encodedLength, and every record made
 * afterwards would be keyed by an offset the draw will never look up.
 */
- (void)setArgumentBuffer:(id)buffer offset:(NSUInteger)offset
{
	if (buffer != nil && ![buffer isKindOfClass:[AliothMetalBuffer class]]) {
		rw_print("the argument buffer is a %s and not one of ours, so "
		         "nothing can be encoded into it\n",
		         class_getName(object_getClass(buffer)));
		[_destination release];
		_destination = nil;
		return;
	}
	if (buffer != nil && [buffer mesaBuffer] == NULL) {
		rw_print("the argument buffer did not come from the compiler "
		         "library, so nothing can be encoded into it\n");
		[_destination release];
		_destination = nil;
		return;
	}
	if (buffer != nil && _layout.alignment != 0 && offset % _layout.alignment != 0) {
		rw_print("an argument buffer offset of %lu is not a multiple of "
		         "this encoder's alignment (%u), so the draw would look for the "
		         "encoding somewhere else\n", (unsigned long)offset, _layout.alignment);
		[_destination release];
		_destination = nil;
		return;
	}
	/* Retained, unlike the other back-pointers in this file, and for a measured
	 * reason: the records live in the compiler library WITH that buffer, so an
	 * application that released it while this encoder still pointed at it would have
	 * rwa_buffer_destroy free the records (and scrub them out of everyone else's) and
	 * leave this object holding a freed MTLBuffer to send -mesaBuffer to. Metal's own
	 * encoder outliving its argument buffer is an application's mistake; a crash in
	 * the driver is ours. */
	[buffer retain];
	[_destination release];
	_destination = buffer;
	_offset = offset;
}

/* Metal's array form: the same destination with an element's worth of offset added. The
 * arithmetic is Metal's own -- encodedLength per element -- and it is here rather than
 * declined because an application that encodes an ARRAY of sets is doing nothing this
 * driver cannot record. */
- (void)setArgumentBuffer:(id)buffer startOffset:(NSUInteger)offset
	     arrayElement:(NSUInteger)element
{
	[self setArgumentBuffer:buffer offset:offset + element * _layout.encoded_length];
}

/* Whether this encoder is in a state to record, said once per site: an id past the set's
 * own members is the mistake worth naming, because Metal would write a handle into the
 * buffer and the shader would read a descriptor that is not there. */
- (BOOL)aliothReady:(NSUInteger)index for:(const char *)what
{
	if (_destination == nil) {
		if (!_complained) {
			rw_print("%s was encoded at id %lu with no argument buffer "
			         "set (Metal's -setArgumentBuffer:offset: has to name one "
			         "first)\n", what, (unsigned long)index);
			_complained = YES;
		}
		return NO;
	}
	if (index >= _layout.member_count) {
		/* Which of the two layouts this is matters to whoever reads the line: a
		 * shader's set is the shader's business and an application cannot change
		 * it, while a set described with MTLArgumentDescriptors is the
		 * application's own and the id it just used is one it did not describe. */
		rw_print("%s was encoded at id %lu of %s that declares %u member%s\n", what,
		         (unsigned long)index,
		         _fromModule ? "a set a shader declares" : "an encoder this "
		                       "application described",
		         _layout.member_count, _layout.member_count == 1 ? "" : "s");
		return NO;
	}
	return YES;
}

/*
 * The three that record. The KIND is the call, as it is in Metal; a member encoded with
 * the wrong one is refused at the draw, by name, where the shader's own declaration is in
 * hand -- not here, because one buffer may be encoded for a set this driver has never
 * seen a shader for.
 *
 * The library's sentence is passed through rather than replaced: it names the id and what
 * went wrong with it.
 */
- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	char why[512] = { 0 };

	if (![self aliothReady:index for:"a buffer"]) {
		return;
	}
	if (buffer != nil && ![buffer isKindOfClass:[AliothMetalBuffer class]]) {
		rw_print("the buffer encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(buffer)));
		return;
	}
	if (mesa.argbuf_encode_buffer([_destination mesaBuffer], _offset, (unsigned)index,
				      [buffer mesaBuffer], offset, why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	} else if (buffer != nil && [(AliothMetalBuffer *)buffer aliothIsMirror]) {
		/* (12-10, W10 P4.3, metal_nocopy=1) a mirror: filled whenever a work binds this argument buffer */
		alioth_arg_mirror_add(_destination, buffer);
	}
}

- (void)setBuffers:(const id *)buffers
	   offsets:(const NSUInteger *)offsets
	 withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setBuffer:buffers[i] offset:offsets ? offsets[i] : 0
			atIndex:range.location + i];
	}
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	char why[512] = { 0 };

	if (![self aliothReady:index for:"a texture"]) {
		return;
	}
	if (texture != nil && ![texture isKindOfClass:[AliothMetalTexture class]]) {
		rw_print("the texture encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(texture)));
		return;
	}
	if (mesa.argbuf_encode_texture([_destination mesaBuffer], _offset, (unsigned)index,
				       [texture mesaTexture], why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	} else if (texture != nil && [(AliothMetalTexture *)texture aliothMirrorRoot] != nil) {
		/* (12-10, W10 P4.3, metal_nocopy=1) a mirror (or a view of one): filled whenever a work binds this buffer */
		alioth_arg_mirror_add(_destination, [(AliothMetalTexture *)texture aliothMirrorRoot]);
	}
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setTexture:textures[i] atIndex:range.location + i];
	}
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	char why[512] = { 0 };

	if (![self aliothReady:index for:"a sampler"]) {
		return;
	}
	if (sampler != nil && ![sampler isKindOfClass:[AliothMetalSampler class]]) {
		rw_print("the sampler encoded at id %lu is a %s and not one of "
		         "ours\n", (unsigned long)index,
		         class_getName(object_getClass(sampler)));
		return;
	}
	if (mesa.argbuf_encode_sampler([_destination mesaBuffer], _offset, (unsigned)index,
				       [sampler mesaSampler], why, sizeof(why)) != 0) {
		rw_print("%s\n", why);
	}
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) {
		[self setSamplerState:samplers[i] atIndex:range.location + i];
	}
}

/*
 * -constantDataAtIndex: is where an application writes a VALUE member -- an `int` or a
 * `float4` inside the set rather than a descriptor -- and it is answered with the real
 * bytes of the argument buffer at that member's place, which is what Metal answers.
 *
 * Nothing of this driver ever reads those bytes, and that is said here because it is the
 * kind of silence that costs a day: a shader that reads a value out of a set is refused
 * when it is TRANSLATED ("a value read out of the set instead of a descriptor",
 * docs/air.md 8.2.1), so an application writing here is writing into memory no shader of
 * ours will be compiled to read. Answering a real pointer is still the right answer --
 * the write lands in the application's own buffer and nothing is corrupted -- while
 * answering NULL would be a crash in the application's memcpy.
 */
- (void *)constantDataAtIndex:(NSUInteger)index
{
	if (![self aliothReady:index for:"constant data"]) {
		return NULL;
	}
	void *bytes = [_destination contents];

	if (bytes == NULL) {
		return NULL;
	}
	RW_ONCE("-constantDataAtIndex: hands back the argument buffer's own "
		"bytes, and nothing in this driver reads them: a shader that reads a VALUE "
		"out of an argument buffer is refused when it is translated, because every "
		"member this frontend binds is a descriptor\n");
	return (char *)bytes + _offset + 8 * index;
}

/*
 * A SET INSIDE A SET, declined by name. The frontend refuses a nested `air.indirect_buffer`
 * when it translates the shader -- one module of Resident Evil 4's 7 620 has one, the
 * kernel that encodes draws on the GPU -- so an encoder for one would be an object whose
 * records no pipeline could ever ask for.
 */
- (id)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
	rw_print("-newArgumentEncoderForBufferAtIndex:%lu asks for an encoder for "
	         "a set INSIDE a set, and this port's frontend refuses a nested argument buffer "
	         "when it translates the shader, so there is nothing to encode for\n",
	         (unsigned long)index);
	return nil;
}

/*
 * The members that are not a buffer, a texture or a sampler. Every one of them is declined
 * BY NAME and for the same reason: the frontend refuses such a member when it translates
 * the shader ("a member that is not a buffer, a texture or a sampler"), so a record here
 * would be a record no draw could use -- and a silent no-op would leave the application
 * believing its set was encoded.
 */
- (void)aliothNoSuchMember:(const char *)what atIndex:(NSUInteger)index
{
	rw_print("%s was encoded at id %lu of an argument buffer, and this port "
	         "binds a buffer, a texture or a sampler member and refuses the rest when the "
	         "shader is translated; this encoding is dropped\n", what, (unsigned long)index);
}

- (void)setRenderPipelineState:(id)state atIndex:(NSUInteger)index
{
	(void)state;
	[self aliothNoSuchMember:"a render pipeline state" atIndex:index];
}
- (void)setRenderPipelineStates:(const id *)states withRange:(NSRange)range
{
	(void)states;
	[self aliothNoSuchMember:"render pipeline states" atIndex:range.location];
}
- (void)setComputePipelineState:(id)state atIndex:(NSUInteger)index
{
	(void)state;
	[self aliothNoSuchMember:"a compute pipeline state" atIndex:index];
}
- (void)setComputePipelineStates:(const id *)states withRange:(NSRange)range
{
	(void)states;
	[self aliothNoSuchMember:"compute pipeline states" atIndex:range.location];
}
/* (2026-12-10, W10 P7.1) the four features among these counted as well (alioth_refused); the encoding is dropped as
 * before -- there is no command buffer here for metal_strict=1 to fail */
- (void)setIndirectCommandBuffer:(id)buffer atIndex:(NSUInteger)index
{
	(void)buffer;
	(void)alioth_refused(RF_ICB, self, _cmd, "an indirect command buffer in an argument buffer: dropped");
	[self aliothNoSuchMember:"an indirect command buffer" atIndex:index];
}
- (void)setIndirectCommandBuffers:(const id *)buffers withRange:(NSRange)range
{
	(void)buffers;
	(void)alioth_refused(RF_ICB, self, _cmd, "indirect command buffers in an argument buffer: dropped");
	[self aliothNoSuchMember:"indirect command buffers" atIndex:range.location];
}
- (void)setAccelerationStructure:(id)structure atIndex:(NSUInteger)index
{
	(void)structure;
	(void)alioth_refused(RF_RAY_TRACING, self, _cmd, "an acceleration structure in an argument buffer: dropped");
	[self aliothNoSuchMember:"an acceleration structure" atIndex:index];
}
- (void)setVisibleFunctionTable:(id)table atIndex:(NSUInteger)index
{
	(void)table;
	(void)alioth_refused(RF_FUNCTION_TABLES, self, _cmd, "a function table in an argument buffer: dropped");
	[self aliothNoSuchMember:"a visible function table" atIndex:index];
}
- (void)setVisibleFunctionTables:(const id *)tables withRange:(NSRange)range
{
	(void)tables;
	(void)alioth_refused(RF_FUNCTION_TABLES, self, _cmd, "function tables in an argument buffer: dropped");
	[self aliothNoSuchMember:"visible function tables" atIndex:range.location];
}
- (void)setIntersectionFunctionTable:(id)table atIndex:(NSUInteger)index
{
	(void)table;
	(void)alioth_refused(RF_FUNCTION_TABLES, self, _cmd, "a function table in an argument buffer: dropped");
	[self aliothNoSuchMember:"an intersection function table" atIndex:index];
}
- (void)setIntersectionFunctionTables:(const id *)tables withRange:(NSRange)range
{
	(void)tables;
	(void)alioth_refused(RF_FUNCTION_TABLES, self, _cmd, "function tables in an argument buffer: dropped");
	[self aliothNoSuchMember:"intersection function tables" atIndex:range.location];
}

@end

/*
 * ---------------------------------------------------------------------------------------
 * -[MTLFunction newArgumentEncoderWithBufferIndex:], which is a method of METAL'S OWN
 * class and is therefore installed at RUNTIME here rather than written as a category.
 *
 * Two decisions, and the first one is measured. Metal's own implementation cannot work on
 * this port:
 *
 *   -[_MTLFunction newArgumentEncoderWithBufferIndex:] (0x181aef7f4) forwards to
 *   ...reflection:binaryArchives: (0x181aef85c), which asks
 *   -[_MTLFunction reflectionWithOptions:binaryArchives:] (0x181aef458) for the
 *   function's reflection -- and that one calls -compiler, which on this port is
 *   -[_MTLDevice compiler] (0x181aac128), a two-instruction stub answering nil
 *   (docs/metal.md 10.7: everything behind Metal's own compiler is nil here). The
 *   builder then walks `[reflection arguments]`, finds a count of zero, and takes its
 *   failure path (0x181aef924):
 *
 *     MTLReportFailure(0, "-[_MTLFunction newArgumentEncoderWithBufferIndex:reflection:"
 *                      "functionReflection:]", 0x22fc,
 *                      @"bufferIndex %lu does not identify an argument buffer")
 *
 *   and returns nil.
 *
 * So the choice is not between Apple's implementation and ours; it is between nil and an
 * encoder. And what Metal was missing is what this port HAS: -[_MTLFunction bitcodeData]
 * works (docs/metal.md 10.12, checked over all eleven functions of AV1SW.metallib), and
 * the frontend reads the set's layout straight out of those bytes. Resident Evil 4 sends
 * this selector; so does any application that writes `[[id(n)]]` structs in MSL instead
 * of building MTLArgumentDescriptors.
 *
 * The second decision is HOW, and a category is the obvious way and the wrong one: a
 * category on `_MTLFunction` makes this dylib import `_OBJC_CLASS_$__MTLFunction`, and a
 * private class symbol that does not bind is a dylib that does not LOAD -- which would
 * take the whole driver down for every Metal client in the process, not just this
 * selector. The one private class symbol this driver does import,
 * `_OBJC_CLASS_$__MTLDevice`, is imported by IOGPU.framework too and has been measured
 * loading on the phone; `ipsw dyld symaddr -b` finds nothing in the cache that imports
 * _MTLFunction's, so nothing says it would bind. class_replaceMethod needs no symbol at
 * all, and it is the same move ensure_spi already makes for MTLDeviceSPI.
 *
 * What it costs, said plainly: the method is replaced for every MTLFunction in the
 * process, Apple's daemons included. Nothing is lost by that -- the implementation it
 * replaces returns nil for all of them, for the reason above -- and nothing else of
 * _MTLFunction is touched.
 */
static id
rw_function_argument_encoder(id self, SEL cmd, NSUInteger index)
{
	id device = ((id (*)(id, SEL))objc_msgSend)(self, sel_getUid("device"));

	(void)cmd;
	if (![device isKindOfClass:[AliothMetalDevice class]]) {
		rw_print("-newArgumentEncoderWithBufferIndex: on a function whose device is "
		         "a %s and not ours\n", class_getName(object_getClass(device)));
		return nil;
	}
	return [(AliothMetalDevice *)device aliothArgumentEncoderForFunction:self
								  bufferIndex:index];
}

/* The same with Metal's out-parameter, which is answered nil: a reflection object needs
 * Metal's own compiler, and every pipeline path of this driver already says so. */
static id
rw_function_argument_encoder_reflection(id self, SEL cmd, NSUInteger index, id *reflection)
{
	if (reflection != NULL) {
		*reflection = nil;
	}
	return rw_function_argument_encoder(self, cmd, index);
}

/* Installed once per process, from ensure_spi -- which runs at +load (Metal loaded us, so
 * Metal is there) and again before the first device is made (a library can also be
 * brought in by hand, before Metal). A process without Metal's class simply has no
 * MTLFunction to answer for. */
static void
ensure_function_encoder(void)
{
	static BOOL installed;
	Class fn = objc_lookUpClass("_MTLFunction");

	if (installed || fn == NULL) {
		return;
	}
	installed = YES;
	class_replaceMethod(fn, sel_getUid("newArgumentEncoderWithBufferIndex:"),
			    (IMP)rw_function_argument_encoder, "@@:Q");
	class_replaceMethod(fn, sel_getUid("newArgumentEncoderWithBufferIndex:reflection:"),
			    (IMP)rw_function_argument_encoder_reflection, "@@:Q^@");
}

/*
 * ---- (2026-12-06, R-9 S0) boot-arg ca_metal=1: this device inside backboardd, for CoreAnimation's Metal compositor ----
 *
 * CoreAnimation composites with Metal whenever its process has a Metal device, and with OpenGL ES only when
 * MTLCreateSystemDefaultDevice() answers nil (CA::WindowServer::EAGLServer::renderer(); CA_ENABLE_OGL is 1 by default).
 * Once its Metal context is made there is no way back inside CA: its asserts and abort_with_payload end the process
 * (R-9 section 1). So "backboardd on Metal" is this device registered there before EAGLServer is made -- the way
 * libhakios.ui registers it in an application, inject_ui.c metal_for_allowed() -- and "back to OpenGL ES" is not
 * registering it.
 *
 * Off by default. The constructor below does it when this library is loaded into backboardd and the boot-arg is there;
 * in any other process, or without the boot-arg, it returns at once and says nothing. Nothing loads this library into
 * backboardd by itself: libhakios.dylib's backboardd branch has to dlopen it when ca_metal=1 is given (before
 * opengl_es(), so the GL library still loads for the fallback), or build.sh's INJECT name backboardd for it.
 *
 * THE STRIKES. A crash of the compositor is a black screen until launchd has started backboardd again; a Metal
 * compositor that crashed at every start would be a black screen for good. So a registration is counted BEFORE it is
 * tried, in CA_METAL_STRIKES (one number; init.c empties /private/var/tmp at every boot, so it is this boot's count), and
 * cleared only once the compositor has shown that it works: CA_METAL_ALIVE_S alive and CA_METAL_ALIVE_BUFFERS command
 * buffers committed on this device (a still screen keeps the strike until enough frames came). At CA_METAL_STRIKE_LIMIT
 * the device is not registered and CA takes OpenGL ES by itself -- a crash loop costs at most two starts of black
 * (R-9 S2 a). A strike that cannot be written is a registration not made: never Metal without the count that brings
 * the screen back. A start that failed cleanly (no device, no compiler library) takes its strike back. Deleting the
 * file, or a reboot, tries Metal again.
 *
 * THE HANG. A compositor waiting for ever is not a crash and would never count: -commitAndWaitUntilSubmitted, sent at
 * every flush that waits, aborts backboardd when its buffer has not run after CA_METAL_HANG_S -- a strike like any crash
 * (the part of R-9 S2 b that is inside this driver; a hang elsewhere still needs the render_update watchdog).
 *
 * Every decision is one "ca_metal=1: ..." line (aliothmetal[backboardd PID]), for the round script to grep.
 */

/* this boot's strikes; a file that is there and cannot be read or holds no number counts as the limit (the safe side) */
static int
alioth_ca_metal_strikes(void)
{
	char text[24] = "", *end;
	int fd = open(CA_METAL_STRIKES, O_RDONLY);
	ssize_t got;
	long n;

	if (fd < 0) {
		return errno == ENOENT ? 0 : CA_METAL_STRIKE_LIMIT;
	}
	got = read(fd, text, sizeof(text) - 1);
	close(fd);
	text[got > 0 ? got : 0] = '\0';
	n = strtol(text, &end, 10);
	if (end == text || n < 0) {
		return CA_METAL_STRIKE_LIMIT;
	}
	return n > 1000 ? 1000 : (int)n;
}

/* written whole or not at all (a new file renamed over the old: a crash mid-write leaves the old count); 0 removes it.
 * NO with errno set. O_EXCL: /private/var/tmp is everyone's, and a link left there is not followed. */
static BOOL
alioth_ca_metal_set_strikes(int strikes)
{
	char text[24];
	int fd, n, saved;
	BOOL ok;

	if (strikes <= 0) {
		return unlink(CA_METAL_STRIKES) == 0 || errno == ENOENT;
	}
	n = snprintf(text, sizeof(text), "%d\n", strikes);
	(void)unlink(CA_METAL_STRIKES ".new");
	if ((fd = open(CA_METAL_STRIKES ".new", O_WRONLY | O_CREAT | O_EXCL, 0644)) < 0) {
		return NO;
	}
	ok = write(fd, text, (size_t)n) == n;
	if (close(fd) != 0) {
		ok = NO;
	}
	if (ok && rename(CA_METAL_STRIKES ".new", CA_METAL_STRIKES) == 0) {
		return YES;
	}
	saved = errno;
	(void)unlink(CA_METAL_STRIKES ".new");
	errno = saved;
	return NO;
}

static void
alioth_ca_metal_hung(void)
{
	rw_print("ca_metal=1: a command buffer of the compositor had not run %d s after -commitAndWaitUntilSubmitted: "
	         "backboardd is ended (abort) so that the hang counts as a strike (" CA_METAL_STRIKES ")\n",
	         CA_METAL_HANG_S);
	abort();
}

/* the strikes cleared once the compositor works: first asked after CA_METAL_ALIVE_S, then every 5 s until enough
 * command buffers were committed */
static void
alioth_ca_metal_watch(void)
{
	static dispatch_source_t timer;

	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
	if (timer == NULL) {
		rw_print("ca_metal=1: no timer to clear the strikes with: this start's strike stays\n");
		return;
	}
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)CA_METAL_ALIVE_S * (int64_t)NSEC_PER_SEC),
	    5ull * NSEC_PER_SEC, NSEC_PER_SEC);
	dispatch_source_set_event_handler(timer, ^{
		static BOOL waiting_said;
		uint64_t buffers = __atomic_load_n(&alioth_ca_metal_buffers, __ATOMIC_RELAXED);

		if (buffers < CA_METAL_ALIVE_BUFFERS) {
			if (!waiting_said) {
				waiting_said = YES;
				rw_print("ca_metal=1: %d s alive, %llu command buffers so far: the strike stays until %d\n",
				         CA_METAL_ALIVE_S, (unsigned long long)buffers, CA_METAL_ALIVE_BUFFERS);
			}
			return;
		}
		if (alioth_ca_metal_set_strikes(0)) {
			rw_print("ca_metal=1: the compositor runs on Metal (%llu command buffers, %d s or more): strikes cleared\n",
			         (unsigned long long)buffers, CA_METAL_ALIVE_S);
		} else {
			rw_print("ca_metal=1: the strikes could not be cleared (%s): the next start of backboardd counts on\n",
			         strerror(errno));
		}
		dispatch_source_cancel(timer);
	});
	dispatch_resume(timer);
}

/*
 * (2026-12-07, R-9 G5) What this device answers to the questions CoreAnimation's new_metal_context asks, read once right
 * after the registration -- the values Apple's tables give were never seen, and they decide the compositor's roads: the
 * families make CA's MetalLimits (Apple1: bits 0x1 0x4 0x8, and '420v'/'420f' surfaces asked for as format 500; Apple2:
 * 0x2 0x10 0x200 0x400, and 'x420' as 505), maxColorAttachments up to 3 the attachments of its passes, the rest its
 * limits and alignments. Two lines (aliothmetal[backboardd PID]), for S1/S2's log check.
 */
static void
alioth_ca_metal_caps(AliothMetalDevice *device)
{
	/* Apple1-8, Mac1-2 (CA asks Mac2 too), Common1-3, Metal3 */
	static const NSInteger families[] = { 1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 2001, 2002, 3001, 3002, 3003,
					      5001 };
	char fams[96] = "";
	NSUInteger (*u)(id, SEL) = (NSUInteger (*)(id, SEL))objc_msgSend;
	BOOL (*b)(id, SEL) = (BOOL (*)(id, SEL))objc_msgSend;
	id (*o)(id, SEL) = (id (*)(id, SEL))objc_msgSend;
	SEL s;

	for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
		if ([device supportsFamily:(MTLGPUFamily)families[i]]) {
			char one[8];

			snprintf(one, sizeof(one), "%s%ld", fams[0] ? " " : "", (long)families[i]);
			strlcat(fams, one, sizeof(fams));
		}
	}
/* (12-09) the selector looked up twice, not kept in `s`: several of these in one call's arguments wrote `s` unsequenced
 * (-Wunsequenced) */
#define CAP_U(name) ([device respondsToSelector:sel_getUid(name)] ? (long)u(device, sel_getUid(name)) : -1L)
#define CAP_B(name) ([device respondsToSelector:sel_getUid(name)] ? (int)b(device, sel_getUid(name)) : -1)
	id vendor = [device respondsToSelector:(s = sel_getUid("vendorName"))] ? o(device, s) : nil;

	rw_print("ca_metal=1: the device answers CoreAnimation: families {%s}, vendorName %s, maxFragmentTextures %ld, "
	         "maxFragmentSamplers %ld, maxColorAttachments %ld, maxTextureWidth2D %ld, maxTextureHeight2D %ld, "
	         "minConstantBufferAlignmentBytes %ld, iosurfaceReadOnlyTextureAlignmentBytes %ld, "
	         "deviceLinearReadOnlyTextureAlignmentBytes %#lx\n", fams,
	         [vendor isKindOfClass:[NSString class]] ? [vendor UTF8String] : "(none)", CAP_U("maxFragmentTextures"),
	         CAP_U("maxFragmentSamplers"), CAP_U("maxColorAttachments"), CAP_U("maxTextureWidth2D"),
	         CAP_U("maxTextureHeight2D"), CAP_U("minConstantBufferAlignmentBytes"),
	         CAP_U("iosurfaceReadOnlyTextureAlignmentBytes"),
	         (unsigned long)CAP_U("deviceLinearReadOnlyTextureAlignmentBytes"));
	rw_print("ca_metal=1: ... memoryless %d, tile shaders %d, raster order groups %d, SIMD-group %d, native FP16 %d, "
	         "YCbCr 12-bit %d, YCbCr packed 12-bit %d, extended XR10 %d (-1: not answered); '420v'/'420f' surfaces come as "
	         "MTLPixelFormatYCBCR8_420_2P (500) on Apple1, %s\n", CAP_B("supportsMemorylessRenderTargets"),
	         CAP_B("supportsTileShaders"), CAP_B("supportsRasterOrderGroups"), CAP_B("supportsSIMDGroup"),
	         CAP_B("supportsNativeHardwareFP16"), CAP_B("supportsYCBCRFormats12"), CAP_B("supportsYCBCRPackedFormats12"),
	         CAP_B("supportsExtendedXR10Formats"), alioth_ycbcr_on() ? "served as an RGBA8 copy (metal_ycbcr)" :
	         "REFUSED (metal_ycbcr=0, or no IOSurface calls): such layers stay empty");
#undef CAP_U
#undef CAP_B
}

/*
 * (2026-12-12, S2.0 f) THE COMPOSITOR'S SHADER CACHES. backboardd runs as mobile, so this device's Mesa keeps ir3's
 * disk cache and the AIR translations (hakios-air-STAMP) in /var/mobile/Library/Caches/hakios-mesa
 * (alioth_shader_cache_env: HOME's Library/Caches; mesa_cache=0: none) -- warm only on a kept /private/var, cold on
 * every RAM boot, where CoreAnimation's ~127 pipelines of a home-screen boot (the 21k-instruction fc_generic among
 * them) are compiled at the compositor's first frames. With ca_metal=1, one line after the registration, on a utility
 * queue (the start is not held up): the directory, its ir3 store (files, MB) and its translation directories (how many
 * stamps, files, MB) -- cold or warm, for S2.1/S2.2's first-frame times.
 *
 * A SEED (a plan, not written): the store of one boot with ca_metal=1 (home, Control Center, the switcher, a video)
 * fetched, shipped read-only in the image and copied into place by init before backboardd starts (the size is the
 * owner's to allow). What stands in the way: both stamps -- ir3's "hakios-%08x" (ir3-disk-cache-darwin.patch) and
 * hakios-air-%08x (air_metal.c xlat_disk_open) -- are the library file's modification time
 * (disk_cache_get_function_timestamp), and build.sh copies the libraries into the image without keeping it (cp, not
 * cp -p): every image assembly makes new stamps, and a seed from any other assembly would never be read. So the seed
 * first needs a stamp from the library's contents (a hash of its __TEXT at build time, or the commit), or an assembly
 * that keeps the times; then a harvest boot per image, or the PC's debug ir3 run over CA's 451 specialised modules
 * (metal-check's corpus) to make the store without the phone.
 */
#include <fts.h>
#include <sys/stat.h>

static void
alioth_ca_metal_cache_line(void)
{
	const char *base = getenv("MESA_SHADER_CACHE_DIR"), *off = getenv("MESA_SHADER_CACHE_DISABLE");
	char *dir;

	if (off != NULL && (off[0] == 't' || off[0] == '1')) {
		rw_print("ca_metal=1: shader caches: none (mesa_cache=0): every pipeline is compiled at each start\n");
		return;
	}
	if (base == NULL || base[0] == '\0') {
		rw_print("ca_metal=1: shader caches: none (no HOME, no MESA_SHADER_CACHE_DIR)\n");
		return;
	}
	if ((dir = strdup(base)) == NULL) {
		return;
	}
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		char *paths[2] = { dir, NULL };
		FTS *fts = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
		FTSENT *e;
		uint64_t files[2] = { 0 }, bytes[2] = { 0 }, stamps = 0, seen = 0;

		while (fts != NULL && (e = fts_read(fts)) != NULL && seen++ < 20000) {
			BOOL air = strstr(e->fts_path, "/hakios-air-") != NULL;

			if (e->fts_info == FTS_D && e->fts_level == 1 && strncmp(e->fts_name, "hakios-air-", 11) == 0) {
				stamps++;
			} else if (e->fts_info == FTS_F) {
				files[air]++;
				bytes[air] += (uint64_t)e->fts_statp->st_size;
			}
		}
		if (fts != NULL) {
			fts_close(fts);
		}
		rw_print("ca_metal=1: shader caches in %s%s: ir3 %llu files %.1f MB; AIR translations %llu files %.1f MB in %llu "
		         "stamp%s -- %s\n", dir, fts == NULL ? " (not there yet)" : "", (unsigned long long)files[0],
		         bytes[0] / 1048576.0, (unsigned long long)files[1], bytes[1] / 1048576.0, (unsigned long long)stamps,
		         stamps == 1 ? "" : "s", files[0] + files[1] == 0 ? "cold: CoreAnimation's pipelines are compiled at its "
		         "first frames" : "warm for this build if its stamps match (a kept /private/var)");
		free(dir);
	});
}

static void
alioth_ca_metal_register(void)
{
	void (*add)(id) = (void (*)(id))dlsym(RTLD_DEFAULT, "MTLAddDevice");
	int strikes = alioth_ca_metal_strikes();
	io_service_t service;
	AliothMetalDevice *device;
	id found;

	if (strikes >= CA_METAL_STRIKE_LIMIT) {
		rw_print("ca_metal=1: %d strikes in " CA_METAL_STRIKES " (starts of the compositor on Metal that crashed or "
		         "hung this boot): NOT registered, CoreAnimation composites with OpenGL ES; remove the file or reboot "
		         "to try Metal again\n", strikes);
		return;
	}
	if (add == NULL) {
		rw_print("ca_metal=1: Metal has no MTLAddDevice: not registered, OpenGL ES\n");
		return;
	}
	/* Metal's own discovery first: MTLAddDevice asserts the _deviceArray it makes (inject_ui.c says how that was
	 * learnt), and a device Metal found by itself is left alone */
	found = MTLCreateSystemDefaultDevice();
	if (found != nil) {
		[found release];
		rw_print("ca_metal=1: Metal has a device of its own here already; nothing added\n");
		return;
	}
	if ((service = IOServiceGetMatchingService(0, IOServiceMatching("IOAcceleratorES"))) == IO_OBJECT_NULL) {
		rw_print("ca_metal=1: no IOAcceleratorES service to hand the device: not registered, OpenGL ES\n");
		return;
	}
	/* the strike first: from here on a crash -- the device's own start included, its GPU client and Mesa's screen --
	 * is counted */
	if (!alioth_ca_metal_set_strikes(strikes + 1)) {
		IOObjectRelease(service);
		rw_print("ca_metal=1: the strike could not be written to " CA_METAL_STRIKES " (%s): NOT registered -- never "
		         "Metal in the compositor without the count that brings OpenGL ES back\n", strerror(errno));
		return;
	}
	device = [[AliothMetalDevice alloc] initWithAcceleratorPort:service];
	IOObjectRelease(service);       /* (the device keeps its own reference) */
	if (device == nil || [device mesaDevice] == NULL) {
		/* without the compiler library every pipeline CA asks for would be refused, and CA ends its process on a
		 * pipeline it does not get (create_pipeline_state's abort_with_payload) */
		rw_print("ca_metal=1: %s: not registered, OpenGL ES (the strike taken back)\n", device == nil ?
		         "the device would not start (-initWithAcceleratorPort: gave nil)" :
		         "the device has no compiler library (libhakios.air, a started GPU)");
		[device release];
		(void)alioth_ca_metal_set_strikes(strikes);
		return;
	}
	/* CoreAnimation's own switches for this compositor (R-9 section 1), read from the environment first -- unless
	 * caenv= already named them: the precompiled-pipeline lookup skipped (its 5 MB of pipelines.desc + functions hold
	 * no pipeline for this GPU), and tile shaders off as well as answered NO */
	setenv("CA_DISABLE_PRECOMPILED_PIPELINES", "1", 0);
	setenv("CA_DISABLE_TILE_SHADERS", "1", 0);
	add(device);                    /* (kept for the process's life, as in an application) */
	alioth_ca_metal_armed = YES;
	alioth_ca_metal_caps(device);   /* (12-07: after armed, so the answers given for backboardd are the ones read) */
	alioth_ca_metal_cache_line();   /* (2026-12-12, S2.0 f: cold or warm) */
	alioth_ca_metal_watch();
	rw_print("ca_metal=1: the port's Metal device is registered in backboardd before its compositor starts -- strike "
	         "%d of %d (" CA_METAL_STRIKES "), cleared after %d s and %d command buffers\n", strikes + 1,
	         CA_METAL_STRIKE_LIMIT, CA_METAL_ALIVE_S, CA_METAL_ALIVE_BUFFERS);
}

/* (2026-12-12, S2.0 a) whether this device is registered in this process for its compositor -- for libhakios.dylib's
 * render watchdog (inject.c ca_metal_watchdog=S), which looks it up after loading this library (the constructor below
 * has run by then) and watches CoreAnimation's frames only when it is */
__attribute__((visibility("default"))) int alioth_ca_metal_is_armed(void);

int
alioth_ca_metal_is_armed(void)
{
	return alioth_ca_metal_armed ? 1 : 0;
}

/*
 * (2026-12-13, S2.4) ca_frames=1's breakdown of one long frame of the window server (inject.c my_render_update): the
 * never-zeroed counts (alioth_frame_t / _n / _c above) taken before a frame by alioth_frame_mark, and what of them
 * happened inside it said by alioth_frame_say when the frame took long. The times of metal_stats=1's kinds come only
 * with metal_stats=1; textures, IOSurface textures, the processor's writes and YCbCr copies always.
 */
enum { FM_N = 2 * ST_N + FC_N };
__attribute__((visibility("default"))) unsigned alioth_frame_mark(uint64_t *marks, unsigned room);
__attribute__((visibility("default"))) void alioth_frame_say(const uint64_t *marks, unsigned n, double frame_ms);

unsigned
alioth_frame_mark(uint64_t *marks, unsigned room)
{
	if (marks == NULL || room < FM_N) {
		return 0;
	}
	for (unsigned i = 0; i < ST_N; i++) {
		marks[i] = __atomic_load_n(&alioth_frame_t[i], __ATOMIC_RELAXED);
		marks[ST_N + i] = __atomic_load_n(&alioth_frame_n[i], __ATOMIC_RELAXED);
	}
	for (unsigned i = 0; i < FC_N; i++) {
		marks[2 * ST_N + i] = __atomic_load_n(&alioth_frame_c[i], __ATOMIC_RELAXED);
	}
	return FM_N;
}

void
alioth_frame_say(const uint64_t *marks, unsigned n, double frame_ms)
{
	uint64_t now[FM_N], d[FM_N];

	if (marks == NULL || n != FM_N || alioth_frame_mark(now, FM_N) != FM_N) {
		return;
	}
	if (alioth_timebase.denom == 0) {
		mach_timebase_info(&alioth_timebase);
	}
	for (unsigned i = 0; i < FM_N; i++) {
		d[i] = now[i] - marks[i];
	}
	const uint64_t *t = d, *c = d + ST_N, *f = d + 2 * ST_N;

	rw_print("ca_frames: a frame of %.1f ms -- in it: %llu command buffers (encode %.1f ms, run %.1f ms, %llu draws in "
	         "%.1f ms of the library, flush %.1f ms, GPU %.1f ms), finish %llu x %.1f ms, waitUntilCompleted %llu x %.1f ms, "
	         "the lock held elsewhere %llu x %.1f ms, nextDrawable %llu x %.1f ms, blits %llu + %llu by the GPU, pipelines "
	         "made %llu in %.1f ms [these with metal_stats=1]; textures made %llu (%.1f MB as one level, %.1f ms), over "
	         "IOSurfaces %llu (%.1f ms), the processor's writes %llu (%.1f MB, %.1f ms), YCbCr copies %llu (%.1f ms); "
	         "Metal's own: functions made %llu (%.1f ms), bitcodeData %llu (%.1f ms) [metal_stats=1]\n",
	         frame_ms, (unsigned long long)c[ST_ENCODE], alioth_ms(t[ST_ENCODE]), alioth_ms(t[ST_RUN]),
	         (unsigned long long)c[ST_DRAW], alioth_ms(t[ST_DRAW]), alioth_ms(t[ST_FLUSH]), alioth_ms(t[ST_GPU]),
	         (unsigned long long)c[ST_FINISH], alioth_ms(t[ST_FINISH]), (unsigned long long)c[ST_WAIT],
	         alioth_ms(t[ST_WAIT]), (unsigned long long)c[ST_LOCK], alioth_ms(t[ST_LOCK]),
	         (unsigned long long)c[ST_DRAWABLE], alioth_ms(t[ST_DRAWABLE]), (unsigned long long)c[ST_BLIT],
	         (unsigned long long)c[ST_BLIT_GPU], (unsigned long long)c[ST_PIPELINE], alioth_ms(t[ST_PIPELINE]),
	         (unsigned long long)f[FC_TEXTURES], f[FC_TEXTURE_BYTES] / 1048576.0, alioth_ms(f[FC_TEXTURE_T]),
	         (unsigned long long)f[FC_SURFACES], alioth_ms(f[FC_SURFACE_T]), (unsigned long long)f[FC_WRITES],
	         f[FC_WRITE_BYTES] / 1048576.0, alioth_ms(f[FC_WRITE_T]), (unsigned long long)f[FC_YCBCR],
	         alioth_ms(f[FC_YCBCR_T]), (unsigned long long)f[FC_FUNCTIONS], alioth_ms(f[FC_FUNCTION_T]),
	         (unsigned long long)f[FC_BITCODES], alioth_ms(f[FC_BITCODE_T]));
}

__attribute__((constructor))
static void
alioth_ca_metal_backboardd(void)
{
	char args[1024] = "";
	size_t len = sizeof(args) - 1;
	const char *name = getprogname(), *at;

	if (name == NULL || strcmp(name, "backboardd") != 0 || sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
		return;
	}
	for (at = args; (at = strstr(at, "ca_metal=1")) != NULL; at += strlen("ca_metal=1")) {
		if ((at == args || at[-1] == ' ') && (at[10] == '\0' || at[10] == ' ')) {
			break;
		}
	}
	if (at == NULL) {
		return;                 /* (off, the default: nothing done, nothing said) */
	}
	/* (2026-12-12, S2.0 b) ca_metal_drill=crash|hang|waithang: the fallback drill (above -commit) */
	for (at = args; (at = strstr(at, "ca_metal_drill=")) != NULL; at++) {
		if (at == args || at[-1] == ' ') {
			const char *v = at + strlen("ca_metal_drill=");
			size_t n = strcspn(v, " ");

			alioth_ca_metal_drill = n == 5 && strncmp(v, "crash", 5) == 0 ? CA_DRILL_CRASH :
			    n == 4 && strncmp(v, "hang", 4) == 0 ? CA_DRILL_HANG :
			    n == 8 && strncmp(v, "waithang", 8) == 0 ? CA_DRILL_WAITHANG : CA_DRILL_NONE;
			if (alioth_ca_metal_drill == CA_DRILL_NONE) {
				rw_print("ca_metal_drill=%.*s: not crash, hang or waithang: no drill\n", (int)(n < 16 ? n : 16), v);
			}
			break;
		}
	}
	@autoreleasepool {
		alioth_ca_metal_register();
	}
	if (alioth_ca_metal_armed && alioth_ca_metal_drill != CA_DRILL_NONE) {
		rw_print("ca_metal_drill=%s: this start of the compositor on Metal is to fail on purpose (%s); at %d strikes the "
		         "next start composites with OpenGL ES\n", alioth_ca_metal_drill == CA_DRILL_CRASH ? "crash" :
		         alioth_ca_metal_drill == CA_DRILL_HANG ? "hang" : "waithang",
		         alioth_ca_metal_drill == CA_DRILL_CRASH ? "abort at its 10th command buffer" :
		         alioth_ca_metal_drill == CA_DRILL_HANG ? "its first flush that waits never returns" :
		         "its first flush that waits, waits for a buffer never committed", CA_METAL_STRIKE_LIMIT);
	}
}

#include "replay_metal.h"
