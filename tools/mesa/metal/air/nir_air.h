/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * AIR -> NIR: Metal shaders (the LLVM bitcode inside a .metallib) into NIR.
 * See docs/air.md of Darwin on redwood for the design and the mapping
 * tables this follows.
 */

#ifndef NIR_AIR_H
#define NIR_AIR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "compiler/shader_enums.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nir_shader nir_shader;
typedef struct nir_shader_compiler_options nir_shader_compiler_options;

/* -- the .metallib container ---------------------------------------------- */

struct air_metallib_function {
   const char *name;
   int type;               /* the container's TYPE tag, see air_metallib_type_name() */
   const void *bitcode;    /* the module, still in its 0x0B17C0DE wrapper */
   size_t bitcode_size;
};

struct air_metallib {
   unsigned version_major, version_minor;
   unsigned num_functions;
   struct air_metallib_function *functions;
};

bool air_metallib_parse(void *mem_ctx, const void *data, size_t size,
                        struct air_metallib *lib, const char **error);
const char *air_metallib_type_name(int type);

/* -- what the translated shader expects of the runtime ---------------------- */

/* Gallium storage images retain 16 slots even with wider compute views. */
#define AIR_MAX_IMAGES 16

enum air_resource_kind {
   AIR_RESOURCE_CONSTANT_BUFFER,    /* UBO at .index */
   AIR_RESOURCE_DEVICE_BUFFER,      /* SSBO at .index */
   AIR_RESOURCE_THREADGROUP_BUFFER, /* sized at dispatch */
   AIR_RESOURCE_TEXTURE,            /* sampler view at .index */
   AIR_RESOURCE_IMAGE,              /* storage image at .index */
   AIR_RESOURCE_SAMPLER,            /* sampler state at .index */
};

/* Metal's `constexpr sampler`, as the 64-bit word a shader carries encodes it.
 *
 * The layout is not guessed and not read off one binary: the names, the enum
 * values and the defaults are in Apple's own metal_stdlib header on the device
 * (`GPUCompiler.framework/.../include/metal/metal_texture`, struct
 * _sampler_state and _get_sampler_state), the field positions come from the
 * encoder that writes the word (llvm::air::AIRSamplerStateEncoder::encode in
 * libGPUCompilerImpl) and the decoder that reads it back
 * (AIRConstSampler::constructFlatReply in AGXCompilerCore, with the flatbuffers
 * schema beside it). Three sources, which is what it took: libGPUCompilerImpl
 * also carries its own AIRAddressMode printer in which zero prints as
 * clamp_to_border, and the string clamp_to_zero does not occur in that binary
 * at all -- read alone it gives a plausible and wrong value for the commonest
 * field.
 *
 * Decoding it against the corpus is the check that it is right: the three words
 * the 456 modules carry come out as sampler(coord::pixel),
 * sampler(coord::pixel, filter::linear) and
 * sampler(coord::pixel, filter::linear, address::clamp_to_zero), with every
 * other field equal to the header's default -- including a lod range of
 * [0, 65504], which is two separate 16-bit halves that a wrong layout would
 * not land on.
 *
 * (2026-12-22) THE ADDRESS CODE 0 AND THE BORDER COLOUR, and the second word.
 * steelbrain/metal2vulkan's decoder (metal2vulkan-air src/abi/sampler.rs
 * from_words, at a9bfbf40) has the same field positions, measured one
 * `constexpr sampler` option at a time out of Apple's metal frontend, and two
 * things this decoder did not: the word has no code of its own for
 * clamp_to_border -- address::clamp_to_border with border_color::opaque_black
 * comes out as address code 0 with border 1 (0x017bff0000080000), with
 * opaque_white as code 0 with border 2 -- and codes 4 to 7 are not written at
 * all. That is the libGPUCompilerImpl printer above read the other way round:
 * code 0 IS "clamp to the border colour", and clamp_to_zero is that with the
 * colour transparent black (the two are the same sampler, so the encoder need
 * not tell them apart). So code 0 with an opaque border decodes as
 * AIR_SAMPLER_CLAMP_TO_BORDER and samples that colour -- it was taken for
 * clamp_to_zero and sampled transparent black -- and a code of 4 to 7 is refused
 * (air_to_nir.c check_sampler_words), as is any other field holding a value the
 * word does not hold and a set bit among the ones that must be zero (60-62;
 * bit 63 marks the one-word form and carries nothing). And the global's TYPE
 * says the form: an i64 is the one word (AIR 2.5 and 2.6), a [2 x i64] two,
 * the second carrying a LOD bias, a half, in its bits 0-15 and zeros above
 * (AIR 2.7 on; metal2vulkan: bias(2.0f) is 0x4000). Not checked again against
 * Apple's own files: no metal_stdlib header or libGPUCompilerImpl is on the PC
 * this was written on. The 4 this enum gave clamp_to_border before was taken
 * for a code of the word; metal2vulkan's measured words never hold it, and no
 * module of the corpus does either (all three of its words have border 0), so
 * no translation that was made before changes.
 */
enum air_sampler_address {
   AIR_SAMPLER_CLAMP_TO_ZERO = 0,   /* code 0 with a transparent black border */
   AIR_SAMPLER_CLAMP_TO_EDGE = 1,   /* the default */
   AIR_SAMPLER_REPEAT = 2,
   AIR_SAMPLER_MIRRORED_REPEAT = 3,
   AIR_SAMPLER_CLAMP_TO_BORDER = 4, /* code 0 with an opaque border: not a code of the word's own */
   AIR_SAMPLER_ADDRESS_INVALID = 5, /* codes 4-7, which the word does not hold (refused while translating) */
};

enum air_sampler_filter {
   AIR_SAMPLER_NEAREST = 0,         /* the default */
   AIR_SAMPLER_LINEAR = 1,
   AIR_SAMPLER_BICUBIC = 2,
};

enum air_sampler_mip_filter {
   AIR_SAMPLER_MIP_NONE = 0,        /* the default */
   AIR_SAMPLER_MIP_NEAREST = 1,
   AIR_SAMPLER_MIP_LINEAR = 2,
};

struct air_sampler_state {
   enum air_sampler_address address[3];   /* s, t, r */
   enum air_sampler_filter mag_filter, min_filter;
   enum air_sampler_mip_filter mip_filter;
   bool pixel_coord;              /* coord::pixel; the default is normalized */
   unsigned compare_func;
   unsigned max_anisotropy;       /* 1 to 16 */
   uint16_t lod_min, lod_max;     /* halves, as their bits */
   unsigned border_color;         /* 0 transparent black, 1 opaque black, 2 opaque white */
   unsigned reduction;            /* AGX does not read this field */
   uint16_t lod_bias;             /* (2026-12-22) a half, as its bits: the two-word form's second word; 0 in one */
};

/* (the K40's) One member of a plain buffer argument's struct, as `air.struct_type_info`
 * lists it: five fields each -- byte offset, size, a flag, the type name, the member
 * name. Metal's pipeline reflection (MTLStructType) is made of these.
 */
struct air_struct_member {
   const char *name;
   const char *type_name;
   unsigned offset, size;
   bool is_struct;    /* the member is a struct of its own (its members are not kept) */
};

struct air_resource {
   enum air_resource_kind kind;
   unsigned index;   /* Metal's [[buffer(n)]], [[texture(n)]], [[sampler(n)]] --
                      * EXCEPT for an argument-buffer member, where it is the
                      * index this frontend allocated: see argbuf_set below */
   unsigned size;    /* air.buffer_size when given, else 0 */
   bool read, write;
   unsigned param;   /* the entry point's parameter; ~0u for an inline sampler */
   const char *name; /* air.arg_name */
   const char *type_name;

   /* (the K40's) What Metal's pipeline reflection reports about an argument, which
    * SpriteKit and SceneKit bind by: they look each argument up BY NAME in
    * -fragmentArguments / -vertexArguments and bind at the index it reports.
    *
    * `unused` is Apple's `air.arg_unused`: the function reads nothing through it, and
    * Metal does not want it bound (MTLArgument.isActive is NO). SceneKit's
    * commonprofile_frag declares three such buffers and binds none of them.
    */
   bool unused;
   unsigned array_length;            /* air.location_index's span: 1 for one argument */
   unsigned type_size, type_align;   /* air.arg_type_size / _align_size; 0 when not given */
   unsigned num_members;             /* a plain buffer's air.struct_type_info */
   struct air_struct_member *members;

   /* A sampler the shader declares itself (Metal's constexpr sampler) rather
    * than one the API binds: the runtime has to create it from this state
    * word and bind it at .index, which the frontend assigns after the API's
    * samplers. The word's layout is not decoded yet -- see docs/air.md.
    */
   bool inline_sampler;
   uint64_t sampler_state;         /* the word itself, for a runtime that wants it raw */
   struct air_sampler_state sampler;  /* ... and decoded */

   /* Metal's `[[raster_order_group(n)]]` on this resource: accesses to it from
    * overlapping fragments happen in rasterization order. -1 when the shader
    * asked for none. a6xx has no per-resource ordering at all -- see
    * air_shader_info.raster_order_groups for what the runtime has to do, and
    * for the note the frontend leaves when a shader asks for this.
    */
   int raster_order_group;

   /* A member of an ARGUMENT BUFFER (`air.indirect_buffer`, Metal's
    * `[[id(n)]]` struct) rather than an argument of its own, and the one place
    * in this structure where `.index` is not Metal's number: ~0u when this
    * resource is a direct argument, otherwise the Metal `[[buffer(n)]]` the
    * SET is bound at and the member's own `[[id(n)]]` inside it.
    *
    * Both halves are needed because the two ends name the member differently
    * and neither name can be derived from the other. The application names it
    * by (set, id): that is what it passes to MTLArgumentEncoder. A member's own
    * `air.location_index` is per set -- set 0's member 0 and set 1's member 0
    * both say 0, and 237 of Resident Evil 4's modules have two sets -- so it is
    * not a binding. The runtime binds by `.index`, which this frontend
    * allocates: one flat counter per kind (buffer, texture, sampler), in
    * (set, member) order, continuing above the highest index any DIRECT
    * argument of that kind already took, so that a member and an argument
    * cannot land in one Gallium slot.
    *
    * The allocation is over every member the set declares, used or not, so
    * that it depends on the metadata alone: the runtime's encoder has to answer
    * `encodedLength` for a set whichever of its members this shader reads, and
    * a numbering that skipped the unread ones would differ between two shaders
    * sharing one set. See docs/air.md section 8.2.
    */
   unsigned argbuf_set;
   unsigned argbuf_id;
};

struct air_varying {
   const char *name;  /* the AIR name that links vertex to fragment */
   unsigned slot;     /* gl_varying_slot assigned by the translator */
   /* (2026-12-14, S2.5) the name both stages give it, air.vertex_output's and air.fragment_input's own string
    * ("generated(10texcoord0ADv2_f)") -- `name` is the argument's name on the fragment side -- for the runtime's check
    * that the two stages' slots agree (air_metal.c varyings_agree) */
   const char *link;
   unsigned components;
   bool flat, centroid, sample, no_perspective;
};

/* What the shader wants of each component of a vertex attribute. The LLVM type
 * cannot say whether an integer is signed -- `int4` and `uint4` are both
 * `<4 x i32>` -- so the sign comes from `air.arg_type_name`, Apple's own
 * reflection string, and from nowhere else. A runtime that checks an
 * MTLVertexFormat against this is checking the shader's declared type against
 * the format's converted type, which is what Metal's own pipeline validation
 * checks.
 */
enum air_attribute_base_type {
   AIR_ATTRIB_FLOAT,   /* `float`, `half` */
   AIR_ATTRIB_INT,     /* `char`, `short`, `int` -- and the fallback with no type name */
   AIR_ATTRIB_UINT,    /* `uchar`, `ushort`, `uint` */
};

/* MTLVertexDescriptor's attributes[0..30] */
#define AIR_MAX_VERTEX_ATTRIBUTES 31

/* One member of a vertex function's `[[stage_in]]` struct: Metal's
 * `[[attribute(n)]]`.
 *
 * AIR does not present the struct at all. Apple's compiler FLATTENS it: every
 * member is an ordinary parameter of the entry point with its own
 * `air.vertex_input` node, and the struct type is nowhere in the module. So
 * there is no layout here and none can be inferred -- an attribute's format,
 * offset, stride and buffer are the MTLVertexDescriptor's, which lives in the
 * API and not in the shader. This table is the shader's HALF of that match:
 * which indices it reads and what it wants each to be.
 */
struct air_vertex_attribute {
   unsigned index;        /* Metal's `[[attribute(n)]]`, `air.location_index` */
   unsigned location;     /* VERT_ATTRIB_GENERIC0 + index, the NIR input's location */
   unsigned components;   /* 1 to 4 */

   /* The NIR input's driver_location, and the one field here a runtime cannot
    * do without: Gallium matches vertex elements to shader inputs BY POSITION,
    * not by location. ir3's setup_input indexes `so->inputs[]` by
    * nir_intrinsic_base -- the driver_location nir_lower_io wrote -- and
    * fd6_vertex_state_create emits VFD_DECODE[i] from `elements[i]` while
    * emit_vfd_dest emits VFD_DEST_CNTL_INSTR[i] from `vs->inputs[i]`. So
    * pipe_vertex_element[i] feeds the input whose driver_location is i, and
    * these are assigned in the order AIR lists the attributes with the UNUSED
    * ones skipped -- for std_vert0_lpf, 0 is attribute 0 and 1 is attribute 3.
    * ~0u when `used` is false.
    */
   unsigned driver_location;

   /* The width the SHADER reads, 8, 16 or 32. The NIR input is 32 bits wide
    * whatever this says, and the narrowing is an instruction in the shader --
    * see docs/air.md: ir3 puts a 16-bit vertex input in the HALF register file
    * and then reports it in `ir3_shader_variant.inputs[]`, which has no half
    * flag, as a full register, which is the number fd6_program.cc programs
    * VFD_DEST_CNTL_INSTR_REGID from. A 32-bit input keeps the hardware fetch
    * in the only regime either freedreno driver uses.
    */
   unsigned bit_size;
   enum air_attribute_base_type base_type;

   const char *name;      /* air.arg_name */
   const char *type_name; /* air.arg_type_name: "float4", "half4", "uchar4" ... */

   /* False when Apple's metadata marks the parameter `air.arg_unused`: the
    * attribute is in the shader's interface and nothing reads it, so there is
    * NO NIR input for it and the runtime need not bind anything. Eight of
    * QuartzCore's fourteen `[[stage_in]]` vertex shaders have one, and a fetch
    * set up for a value nothing reads costs a VFD slot and a binding the
    * application's descriptor may legally not have configured at all.
    */
   bool used;

   /* The implicit function-constant predicate that gates this attribute, as
    * Apple's metadata names it (`vtx_attr_has_texcoords`), or NULL. The
    * parameter EXISTS either way -- the entry point's signature is fixed --
    * so the attribute is translated either way; what the predicate decides is
    * whether the shader reads it, and the value of that predicate comes from
    * the function constants the pipeline supplies. There is no index to give:
    * these globals are not in `!air.function_constants`, they are computed by
    * the module's `air.static_init` constructor from the constants that are.
    */
   const char *function_constant;
};

struct air_shader_info {
   gl_shader_stage stage;     /* MESA_SHADER_NONE for an air.visible function */
   const char *entry_point;
   unsigned num_resources;
   struct air_resource *resources;
   unsigned num_varyings;     /* vertex outputs or fragment inputs */
   struct air_varying *varyings;

   /* The `[[stage_in]]` members of a vertex function, in the order AIR lists
    * them (which is the order of the entry point's parameters and NOT the
    * order of the attribute indices: QuartzCore's std_vert0_lpf declares
    * 0, 1, 3). Empty for every other stage, and empty for a vertex shader that
    * reads its vertices out of a buffer indexed by air.vertex_id -- Apple's
    * three in the GL renderer and twenty-five of QuartzCore's thirty-nine.
    */
   unsigned num_vertex_attributes;
   struct air_vertex_attribute *vertex_attributes;

   /* One bit per Metal attribute index that the shader actually READS: the set
    * the pipeline's MTLVertexDescriptor must configure. An attribute marked
    * air.arg_unused is in vertex_attributes and not here. One caveat, which the
    * translation also leaves as a note: an attribute gated by a function
    * constant has its bit set whatever the constant says, because the parameter
    * exists either way -- see air_vertex_attribute.function_constant before
    * demanding a binding for a bit of this mask.
    */
   unsigned vertex_attributes_read;

   unsigned num_render_targets;
   /* The render targets a fragment shader READS -- Metal's `[[color(n)]]` argument,
    * framebuffer fetch -- one bit per target. It is separate from num_render_targets,
    * which is what the stage writes, because the two need not overlap: QuartzCore's
    * `inplace_copy` reads target 0 and declares no colour output at all, and its
    * `path_blit_frag` reads target 2 while writing 0, 1 and 2.
    */
   unsigned fbfetch_targets;

   /* The raster order groups the shader declares on its resources, one bit
    * each; 0 when it declares none.
    *
    * a6xx cannot give what this asks for. Metal's guarantee is per RESOURCE --
    * two fragments that overlap are ordered against each other for the
    * resources in a group and not for anything else -- and the only knob the
    * hardware has is per DRAW: GRAS_SC_CNTL.SINGLE_PRIM_MODE, which
    * freedreno drives from pipe_blend_state.blend_coherent (fd6_emit.cc,
    * build_prim_mode). So a runtime that sets blend_coherent for any pipeline
    * whose shader has a non-zero raster_order_groups gives the shader MORE
    * synchronisation than it asked for, which is safe and slower; there is no
    * way to give exactly what it asked for, and no way to give less.
    *
    * The frontend does not refuse such a shader -- the coarser guarantee is
    * still a correct one -- but it does not pass over it in silence either:
    * every resource with a group leaves a note in `notes`, which
    * `air2nir --report` prints and tools/air/corpus.py counts.
    */
   unsigned raster_order_groups;

   /* What was translated with a caveat: a shader this frontend accepted while
    * giving something other than exactly what the module asked for. Nothing
    * here is an error -- an error is a refusal and air_to_nir returns NULL for
    * it -- and nothing here is advice. Each note names a thing the module asked
    * for and what was done instead, so that it is in the log at translation
    * time rather than only in a document.
    */
   unsigned num_notes;
   const char **notes;

   unsigned threadgroup_bytes; /* static threadgroup memory */

   /* (the K40's, 11-17) The kernel reads threadgroup_position_in_grid, threadgroups_per_grid or threads_per_grid: the
    * grid's shape in threadgroups, which a dispatch split into pieces (a grid that does not divide into its
    * threadgroups: rwa_dispatch_base) would give each piece wrongly. thread_position_in_grid is right in a piece.
    */
   bool reads_group_grid;

   /* (W10 P3.5) The SIMD-group width a kernel was translated for, when it is not the implementation's: 32 with
    * boot-arg metal_simd32=1 (air_simd32_width), every SIMD-group function clustered to it -- what the pipeline's
    * threadExecutionWidth then reports. 0: the implementation's SIMD-group (the switch off, or not a kernel).
    */
   unsigned simd_width;
};

/* The word, field by field. A runtime that holds only `sampler_state` can call
 * this; `air_resource.sampler` is what it returns. (2026-12-22) The one-word
 * form; air_decode_sampler_words takes the two-word form's second word too.
 */
struct air_sampler_state air_decode_sampler_state(uint64_t word);
struct air_sampler_state air_decode_sampler_words(uint64_t word0, uint64_t word1);

/* -- the translator --------------------------------------------------------- */

struct air_constant_value {
   unsigned index;     /* the function constant's index */
   uint64_t bits;      /* its value, as the bits of its type */
};

struct air_to_nir_options {
   const struct air_constant_value *constants;
   unsigned num_constants;

   /* Translate an air.visible library function by generating an entry point
    * that calls it: argument i read from device buffer 0 at byte 16*i, the
    * return value written to device buffer 1 at offset 0, one thread. Metal's
    * own way of using these functions is to stitch them into a caller at
    * pipeline time (air.stitching_info in their metadata), which this frontend
    * does not implement; the wrapper exists so that a library function's body
    * can be run and compared at all. A shader produced this way is not an
    * entry point of the corpus and is counted separately.
    */
   bool library_wrapper;

   /* (the K40's, 11-17) The constants are the module's own, each of value zero -- what air_module_function_constants
    * hands a caller to pass back as `constants` -- read from the same parse of the bitcode instead of a second one.
    * `constants` and `num_constants` are then not read. Reading a module is most of a translation: making a render
    * pipeline spent 0.8-1.8 ms of its 1.1-2.5 ms translating its two stages (round b57), each read twice.
    */
   bool module_constants;

   /* (the K40's, 11-17) A kernel's threadgroup_position_in_grid, threadgroups_per_grid and threads_per_grid from
    * its launch's kernel inputs (nir load_kernel_input, AIR_GRID_INPUT_* below; Gallium pipe_grid_info.input), not
    * from the launch's own grid: a dispatch whose threads do not divide into its threadgroups is run as launches of
    * pieces (rwa_dispatch_grid), and each piece must see the whole grid. thread_position_in_grid keeps its base
    * (load_base_workgroup_id). For a GPU driver that takes kernel inputs in a compute shader (ir3, with
    * tools/mesa/metal/ir3-thread-grid-input.patch); air_shader_info.reads_group_grid says whether the shader reads
    * them, and then the compute state wants AIR_GRID_INPUT_BYTES of input.
    */
   bool grid_inputs;

   /* (the K40's, 2026-12-14, S2.5) `constants` are a PIPELINE'S OWN (rwa_render_create_fc; air2nir with AIR_FC set),
    * and the module is translated as Metal's specialisation would leave it: an argument or a result field whose
    * air.function_constant predicate comes out false on them is not there -- no resource, varying slot, attribute
    * or output (the uber shaders link their stages by those slots) -- and a branch or a select the constants decide is
    * decided while translating, so that code they rule out, which may use what they left out, is not translated. A
    * predicate the module's air.static_init does not decide is a refusal. False: as before.
    */
   bool specialize;
};

/* (the K40's, 11-17) the kernel inputs of grid_inputs, 32-bit words at these byte offsets: the launch's first
 * threadgroup in the whole grid (x, y, z), the whole grid's threadgroups (rounded up) and its threads */
#define AIR_GRID_INPUT_GROUP_BASE 0
#define AIR_GRID_INPUT_GROUPS     16
#define AIR_GRID_INPUT_THREADS    32
#define AIR_GRID_INPUT_BYTES      48

/* (the K40's, 11-18) a [[threadgroup(n)]] argument's base offset in shared memory, n < AIR_TG_BUFFERS: a 32-bit
 * load_kernel_input at AIR_TG_BASE_INPUT + 4 * n, a MARKER the runtime replaces with the constant when it makes the
 * compute state for a dispatch's lengths (static threadgroup memory first, then each buffer in index order) -- never
 * uploaded, and far from the grid inputs above */
#define AIR_TG_BUFFERS            8
#define AIR_TG_BASE_INPUT         256

/* (the K40's, 11-18) the markers above replaced for one dispatch's lengths (bytes, index by index; 0 for a buffer
 * the shader does not declare): static threadgroup memory first, then the buffers in index order; returns the whole
 * shared size, which nir->info.shared_size becomes (air_finalize.c) */
unsigned air_place_threadgroup_buffers(nir_shader *nir, const unsigned lengths[AIR_TG_BUFFERS]);

/* (the K40's, 11-18) a translated shader made what a Gallium driver takes: system values lowered (on the GPU
 * -- fs_position_is_sysval -- [[point_coord]] as the input at VARYING_SLOT_PNTC), a vertex stage's outputs numbered
 * by slot, I/O as intrinsics. The Metal library's (air_metal.c) and the PC ir3_compiler's (air-ir3.patch) one road;
 * base_group keeps a kernel's load_base_workgroup_id (air_finalize.c). */
void air_finalize_for_gallium(nir_shader *nir, bool fs_position_is_sysval, bool base_group);
/* (12-09) the same with the I/O left as variables when lower_io is false: llvmpipe's (the PC's bench only) */
void air_finalize_for_gallium_io(nir_shader *nir, bool fs_position_is_sysval, bool base_group, bool lower_io);

/* (the K40's, 11-17) every array and string of `src` copied under mem_ctx into `dst` (which may be `src`): what
 * air_to_nir does to the info it hands back, for a caller that keeps a translation and hands out copies of it */
void air_shader_info_copy(void *mem_ctx, struct air_shader_info *dst, const struct air_shader_info *src);

/* (the K40's, 11-18) a translation (air_to_nir's NIR and info) into a blob and back, for a cache on disk
 * (air_serialize.c); the deserialized NIR and the info's arrays and strings under mem_ctx. NULL (and the info zeroed)
 * for a blob that is not a whole translation. */
struct blob;
bool air_translation_serialize(struct blob *b, const nir_shader *nir, const struct air_shader_info *info);
nir_shader *air_translation_deserialize(void *mem_ctx, const nir_shader_compiler_options *options, const void *data,
                                        size_t size, struct air_shader_info *info);

/* (the K40's, 11-17) where translations' time went since the last call, zeroed: out[0] translations, out[1] ns
 * reading modules, out[2] ns translating bodies, out[3] ns structurizing, inlining and copying infos out */
void air_translation_times(uint64_t out[4]);

/* Translates one AIR module (one function of a .metallib). entry_point may
 * be NULL: the module's own entry point is taken. On failure returns NULL
 * and sets *error (allocated under mem_ctx) to "<category>: <what>", where
 * the category is one of
 *
 *    reader       the bitcode could not be read
 *    stage        no entry point, or not one this translator knows
 *    interface    an entry-point metadata key not handled yet
 *    instruction  an LLVM instruction or form not handled yet
 *    intrinsic    an air.* (or llvm.*) function not handled yet
 *
 * so the corpus report can count them. *info, when non-NULL, describes what
 * the shader expects to be bound (allocated under mem_ctx).
 */
nir_shader *air_to_nir(void *mem_ctx, const void *bitcode, size_t size,
                       const char *entry_point,
                       const struct air_to_nir_options *options,
                       const nir_shader_compiler_options *nir_options,
                       struct air_shader_info *info, const char **error);

/* The function constants the module declares, with .bits zero: a caller
 * fills in the values it will specialize with. Returns how many there are.
 */
unsigned air_module_function_constants(void *mem_ctx, const void *bitcode, size_t size,
                                       struct air_constant_value **out);

/* What the module is, without translating it: the stage from its metadata
 * (MESA_SHADER_NONE for visible functions, -1 when unknown) and the air.*
 * functions it calls, NUL-separated in *calls.
 */
int air_module_stage(void *mem_ctx, const void *bitcode, size_t size, const char **calls,
                     const char **error);

/* (the K40's, 11-27) HAKIOS_AIR_PTR_SLOTS=1 (boot-arg metal_ptr_slots=1): pointers kept in locals are
 * translated (air_to_nir.c store_pointer_slot); read once a process */
bool air_pointer_slots_enabled(void);

/* (12-06, W8) boot-arg metal_fc_locations=1 (HAKIOS_AIR_FC_LOCATIONS=1 in a host build): a resource index computed
 * from function constants is worked out (air_to_nir.c fc_location; the idea of oosexgang/hakios-xnu-kernel common
 * 80dfcc2e); off, such a resource is refused by name. Read once a process. */
bool air_fc_locations_enabled(void);

/* (W10 P3.5) boot-arg metal_simd32=1 (HAKIOS_AIR_SIMD32=1 in a host build): every kernel on Metal's exact 32-lane
 * SIMD-group, a 32-lane cluster of the hardware wave (air_intrinsics.c "metal_simd32"). The cluster's width, 0 when
 * off; HAKIOS_AIR_SIMD32_LANES=4, 8 or 16 makes the cluster narrower (tests on a software screen, whose SIMD-group is
 * 4 to 16 lanes). Read once a process; part of the translation cache's key (air_metal.c translate_disk). */
unsigned air_simd32_width(void);

/* (2026-12-21) boot-arg metal_split_locals=1 (HAKIOS_AIR_SPLIT_LOCALS=1 in a host build): an alloca that is only
 * loaded and stored as 32-bit words through its own getelementptrs is a local array of its own (air_to_nir.c
 * split_locals), not bytes of the one scratch block -- ir3 keeps such an array in registers when it is at most 256
 * bytes, where scratch is private memory (ldp/stp) for every pixel. Read once a process; part of the translation
 * cache's key (air_metal.c translate_disk). */
bool air_split_locals_enabled(void);

/* (2026-12-22) boot-arg metal_fp_contract=1 (HAKIOS_AIR_FP_CONTRACT=1 in a host build): a float add, subtract,
 * multiply or divide that Metal compiled in its fast mode (nnan ninf nsz) is not `exact` in NIR, so NIR may fuse a
 * multiply into the add after it and reassociate (air_to_nir.c fp_contract_licensed): a different last bit. Read
 * once a process; part of the translation cache's key (air_metal.c translate_disk). */
bool air_fp_contract_enabled(void);

/* Boot-arg metal_isam_ssbo=1 (HAKIOS_METAL_ISAM_SSBO=1 in a host build): 16- and 32-bit loads from a device buffer
 * nothing in the stage can write are marked reorderable (air_to_nir.c sample_read_only_buffers), which ir3 reads
 * through the texture cache (isam) and not around it (ldib). Off by default. Read once a process; part of the
 * translation cache's key (air_metal.c translate_disk). */
bool air_isam_ssbo_enabled(void);

/* On by default. Independent boot switches for the scalar clip plane and
 * Metal integer bit operations. Both participate in the disk cache key. */
bool air_scalar_clip_enabled(void);
bool air_integer_bits_enabled(void);

#ifdef __cplusplus
}
#endif

#endif /* NIR_AIR_H */
