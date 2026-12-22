/*
 * Copyright © 2026 Darwin on redwood contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * (the K40's, 11-18) What a Gallium driver expects of a shader it is handed: NIR's own system values lowered to the
 * hardware's, and I/O as intrinsics rather than variables -- ONE function now, used by the Metal library
 * (air_metal.c make_stage_cso / compute_state_for) and by the PC's ir3_compiler (tools/mesa/metal/air-ir3.patch,
 * load_air). Until 11-18 the PC tool did its own three passes, so a lowering that lived only in the library was never
 * exercised on the PC: [[point_coord]]'s (5d3c03c) looked fine there and did nothing on the phone (round b84).
 * air_run.c keeps its own copy (softpipe's road).
 */

#include "nir.h"
#include "util/set.h"
#include "nir_builder.h"
#include "nir_air.h"

static int
type_size_vec4(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

/* load_point_coord -> a load of the input at VARYING_SLOT_PNTC, made at its first use */
struct pntc_lowering {
   nir_shader *nir;
   nir_variable *var;
};

static bool
lower_point_coord(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct pntc_lowering *st = data;
   if (intr->intrinsic != nir_intrinsic_load_point_coord)
      return false;
   if (!st->var) {
      st->var = nir_variable_create(st->nir, nir_var_shader_in, glsl_vec_type(2), "point_coord");
      st->var->data.location = VARYING_SLOT_PNTC;
      st->var->data.driver_location = st->nir->num_inputs++;
      st->var->data.interpolation = INTERP_MODE_NONE;   /* as GL's gl_PointCoord varying: replaced, not interpolated */
   }
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *v = nir_load_var(b, st->var);
   /* T turned over: freedreno's replacement is GL's orientation, and a Metal pass is drawn the other way up here --
    * round b85 read the point's top left as (12, 243) and its bottom left as (12, 12), Metal's being (0, 0) at the top
    * left (System Check metal.point.coord) */
   v = nir_vec2(b, nir_channel(b, v, 0), nir_fsub_imm(b, 1.0, nir_channel(b, v, 1)));
   if (intr->def.bit_size != 32)
      v = nir_f2fN(b, v, intr->def.bit_size);
   nir_def_rewrite_uses(&intr->def, v);
   nir_instr_remove(&intr->instr);
   return true;
}

/* a load_scratch / store_scratch this pass can turn into array elements: 32-bit words at a 4-byte-aligned offset */
static bool
scratch_word_access(nir_intrinsic_instr *intr)
{
   bool load = intr->intrinsic == nir_intrinsic_load_scratch;
   unsigned bits = load ? intr->def.bit_size : intr->src[0].ssa->bit_size;
   return bits == 32 && nir_intrinsic_align_mul(intr) >= 4 && nir_intrinsic_align_offset(intr) % 4 == 0;
}

/*
 * (the K40's, 11-18) A SHADER'S SCRATCH AS A LOCAL ARRAY, for ir3 to keep in registers. The frontend makes every alloca
 * (a local array, a struct reached by pointer) byte-addressed scratch -- load_scratch / store_scratch, which ir3 emits
 * as ldp / stp of private memory, through the caches. Given the same array as a function_temp variable, ir3 does what
 * Mesa's own frontends get: nir_opt_large_constants, vars_to_ssa for the elements reached at constant indices, an
 * indirect register array (nir_lower_locals_to_regs) for the rest, and private memory only past 256 bytes
 * (nir_lower_vars_to_scratch's threshold in ir3_nir.c). So a shader whose scratch is at most 256 bytes and only ever
 * read and written as aligned 32-bit words gets a uint[size / 4] instead: each word of an access one element, at the
 * offset / 4. Anything else -- 8-, 16- or 64-bit accesses, more than 256 bytes, scratch in a second function -- stays
 * as it was. The owner's apps had 28 such functions after a26c7b5 (Flutter's Porter-Duff and advanced blends,
 * Telegram's media editor, premium and liquid-glass shaders).
 */
static bool
scratch_to_local_array(nir_shader *nir)
{
   if (!nir->scratch_size || nir->scratch_size > 256 || nir->scratch_size % 4)
      return false;
   nir_function_impl *entry = nir_shader_get_entrypoint(nir);
   if (!entry)
      return false;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
            if (intr->intrinsic != nir_intrinsic_load_scratch && intr->intrinsic != nir_intrinsic_store_scratch)
               continue;
            if (impl != entry || !scratch_word_access(intr))
               return false;
         }
      }
   }

   nir_variable *var = nir_local_variable_create(entry, glsl_array_type(glsl_uint_type(), nir->scratch_size / 4, 4),
                                                 "air_scratch");
   nir_builder b = nir_builder_create(entry);
   nir_foreach_block(block, entry) {
      nir_foreach_instr_safe(instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         bool load = intr->intrinsic == nir_intrinsic_load_scratch;
         if (!load && intr->intrinsic != nir_intrinsic_store_scratch)
            continue;
         b.cursor = nir_before_instr(instr);
         nir_def *word = nir_ushr_imm(&b, intr->src[load ? 0 : 1].ssa, 2);
         nir_deref_instr *array = nir_build_deref_var(&b, var);
         if (load) {
            nir_def *comps[NIR_MAX_VEC_COMPONENTS];
            for (unsigned i = 0; i < intr->def.num_components; i++)
               comps[i] = nir_load_deref(&b, nir_build_deref_array(&b, array, nir_iadd_imm(&b, word, i)));
            nir_def_rewrite_uses(&intr->def, nir_vec(&b, comps, intr->def.num_components));
         } else {
            nir_def *value = intr->src[0].ssa;
            unsigned mask = nir_intrinsic_write_mask(intr);
            for (unsigned i = 0; i < value->num_components; i++)
               if (mask & (1u << i))
                  nir_store_deref(&b, nir_build_deref_array(&b, array, nir_iadd_imm(&b, word, i)),
                                  nir_channel(&b, value, i), 1);
         }
         nir_instr_remove(instr);
      }
   }
   nir->scratch_size = 0;
   nir_metadata_preserve(entry, nir_metadata_control_flow);
   return true;
}

/* a threadgroup buffer's base marker (nir_air.h AIR_TG_BASE_INPUT) -> its offset */
static bool
place_tg_marker(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const unsigned *base = data;
   if (intr->intrinsic != nir_intrinsic_load_kernel_input)
      return false;
   unsigned at = nir_intrinsic_base(intr);
   if (at < AIR_TG_BASE_INPUT || at >= AIR_TG_BASE_INPUT + 4 * AIR_TG_BUFFERS || (at - AIR_TG_BASE_INPUT) % 4)
      return false;
   b->cursor = nir_before_instr(&intr->instr);
   nir_def_rewrite_uses(&intr->def, nir_imm_int(b, base[(at - AIR_TG_BASE_INPUT) / 4]));
   nir_instr_remove(&intr->instr);
   return true;
}

/*
 * (the K40's, 11-18) Where a compute shader's threadgroup buffers go, for one dispatch's lengths (Metal's
 * -setThreadgroupMemoryLength:atIndex:, each rounded up to 16): the shader's static threadgroup memory first
 * (nir->info.shared_size, aligned to 16), then every buffer in index order -- one the shader does not declare has
 * length 0 and takes no room. Each base marker becomes its offset, and nir->info.shared_size the whole, which is
 * returned. The Metal library calls it as it makes the compute state for those lengths (air_metal.c
 * compute_state_for), the PC's ir3_compiler with lengths of its own (air-ir3.patch).
 */
unsigned
air_place_threadgroup_buffers(nir_shader *nir, const unsigned lengths[AIR_TG_BUFFERS])
{
   unsigned base[AIR_TG_BUFFERS], at = ALIGN_POT(nir->info.shared_size, 16);
   for (unsigned i = 0; i < AIR_TG_BUFFERS; i++) {
      base[i] = at;
      at += ALIGN_POT(lengths[i], 16);
   }
   nir_shader_intrinsics_pass(nir, place_tg_marker, nir_metadata_control_flow, base);
   nir->info.shared_size = at;
   return at;
}

/*
 * (the K40's, 11-27; HAKIOS_AIR_OUT_ONCE=1, boot-arg metal_out_once=1, off by default) AN OUTPUT STORED ON TWO PATHS.
 * A Metal function that returns from inside a branch stores its returned struct there (air_to_nir.c emit_return),
 * so an output is stored in more than one block. ir3 keeps the last store it compiles as THE output (its
 * outputs[] at nir->ir3), whichever path ran, and the end's collect then uses a value that does not dominate it --
 * ir3's register allocator asserted "handle_live_in: physreg != ~0" (release: SIGSEGV) on Photos' grid renderer
 * (PhotosUICore fragment_main). Mesa's own frontends make outputs temporaries that are copied out once, at the end
 * (nir_lower_io_to_temporaries); this does the same, and only for a shader that stores some output twice, so every
 * other translation stays what it was.
 */
static bool
outputs_stored_twice(nir_shader *nir)
{
   struct set *seen = _mesa_pointer_set_create(NULL);
   bool twice = false;

   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *st = nir_instr_as_intrinsic(instr);
            if (st->intrinsic != nir_intrinsic_store_deref)
               continue;
            nir_variable *var = nir_deref_instr_get_variable(nir_src_as_deref(st->src[0]));
            if (!var || var->data.mode != nir_var_shader_out)
               continue;
            /* or stored anywhere but the last block: on some path not at all (a discard), the same thing to ir3 */
            if (block != nir_impl_last_block(impl) || _mesa_set_search(seen, var)) {
               twice = true;
               break;
            }
            _mesa_set_add(seen, var);
         }
      }
   }
   _mesa_set_destroy(seen, NULL);
   return twice;
}

static bool
out_once_enabled(void)
{
   static int on = -1;

   if (on < 0) {
      const char *e = getenv("HAKIOS_AIR_OUT_ONCE");
      on = e && e[0] == '1';
   }
   return on;
}

static bool
env_on(const char *name)
{
   const char *e = getenv(name);
   return e && e[0] == '1';
}

/*
 * (2026-12-10, W11) A VERTEX STAGE'S 16-BIT OUTPUTS STORED AS 32 BITS. Metal lets a vertex function return a half
 * varying -- Impeller's porter_duff_blend.vert, `out mediump f16vec4 v_color`, the colour of every
 * ColorFilter.mode(colour, mode) over a layer; shadow_vertices' v_gaussian is Impeller 3.41's other one; 157 of the
 * 630 vertex functions in the 16.5 system libraries and the apps' corpus have one -- and ir3 then keeps it in a half
 * register (hr0.x) and marks outputs[].half. But the a6xx's SP_VS_OUT_REG takes a full
 * register: ir3_link_shaders hands fd6 the bare regid (no HALF_REG_ID, which the 8-bit field could not hold
 * anyway), so the varying unit reads the full register of that number and the fragment stage gets whatever is in
 * it. LocalSend's Receive logo: the image's own teal (0,128,128) instead of the theme's primary (0,106,96), and
 * blocks of foreign colours on the 288x112 bins of its 1125x2436 pass. Mesa's own front-ends never make such an
 * output (turnip has storageInputOutput16 = false; GL keeps vertex outputs highp and lowers only fragment inputs
 * to mediump), so the value is converted to 32 bits before the store, as they would have it; the fragment stage
 * may keep reading 16 bits where it interpolates -- ir3 interpolates in 32 and converts (vertices_uber's v_color is
 * that pair already) -- but not where it reads the input flat (widen_fs_flat_inputs16 below, 2026-12-22).
 * HAKIOS_AIR_VS_OUT32=1 (boot-arg metal_vs_out32=1); after nir_lower_io, on the store_output intrinsics.
 */
static bool
widen_store_output16(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_store_output || intr->src[0].ssa->bit_size != 16)
      return false;
   nir_def *v = intr->src[0].ssa;
   nir_alu_type base = nir_alu_type_get_base_type(nir_intrinsic_src_type(intr));
   b->cursor = nir_before_instr(&intr->instr);
   nir_def *w = base == nir_type_float ? nir_f2f32(b, v) :
                base == nir_type_int ? nir_i2i32(b, v) : nir_u2u32(b, v);
   nir_src_rewrite(&intr->src[0], w);
   nir_intrinsic_set_src_type(intr, (nir_alu_type)(base | 32));
   return true;
}

/* a 16-bit vector or scalar variable's type made its 32-bit kind (float16 -> float, int16 -> int, uint16 -> uint) */
static void
widen_var_type16(nir_variable *var)
{
   const struct glsl_type *t = var->type;
   if (!glsl_type_is_vector_or_scalar(t) || !glsl_type_is_16bit(t))
      return;
   enum glsl_base_type bt = glsl_get_base_type(t);
   bt = bt == GLSL_TYPE_FLOAT16 ? GLSL_TYPE_FLOAT : bt == GLSL_TYPE_INT16 ? GLSL_TYPE_INT : GLSL_TYPE_UINT;
   var->type = glsl_vector_type(bt, glsl_get_vector_elements(t));
}

static void
widen_vs_outputs16(nir_shader *nir)
{
   if (nir->info.stage != MESA_SHADER_VERTEX)
      return;
   if (!nir_shader_intrinsics_pass(nir, widen_store_output16, nir_metadata_control_flow, NULL))
      return;
   /* (2026-12-22) the derefs nir_lower_io left behind, dead, out first: they keep the 16-bit type, and ir3's
    * nir_lower_io_to_temporaries retargets every deref of an output to a copy of the (widened) variable --
    * nir_validate's "instr->type == instr->var->type" after it, in the PC's debug ir3, for 12 of Yamanote Rush's
    * vertex stages (a release build does not validate, and the dead derefs went with the next DCE) */
   nir_remove_dead_derefs(nir);
   /* and the variables' types, for whatever in ir3 still walks them */
   nir_foreach_shader_out_variable(var, nir)
      widen_var_type16(var);
}

/*
 * (2026-12-22) A FRAGMENT STAGE'S 16-BIT FLAT INPUTS READ AS 32 BITS -- the other side of widen_vs_outputs16. An
 * interpolated input is read by bary.f, which interpolates the 32 bits the vertex stage stored and converts on the
 * way into a half register, so it may stay 16 bits. A flat one is read by flat.b, and flat.b into a half register
 * takes the varying's storage as halves: component 0 the low half of the first 32-bit value, component 1 its high
 * half. System Check's Scene test: a [[flat]] half4 colour of (0.5, 0.25, 0.125) arrived as (0, 1.75, 0), the two
 * halves of 0.5's 0x3F000000. So such an input is loaded as the 32 bits the vertex stage stored and narrowed in the
 * shader -- f2f16 of the f2f32 of a half is that half exactly, and an integer's low 16 bits are what i2i32 / u2u32
 * extended -- and its variable says 32 bits too. Under the same switch as widen_vs_outputs16, so that the two sides
 * always agree; the library's own vertex stage (RWA_TEX_*) stores 32 bits as well. After nir_lower_io: a flat input
 * is a load_input there, an interpolated one a load_interpolated_input.
 */
static bool
widen_load_input16(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   if (intr->intrinsic != nir_intrinsic_load_input || intr->def.bit_size != 16)
      return false;
   nir_alu_type base = nir_alu_type_get_base_type(nir_intrinsic_dest_type(intr));
   intr->def.bit_size = 32;
   nir_intrinsic_set_dest_type(intr, (nir_alu_type)(base | 32));
   b->cursor = nir_after_instr(&intr->instr);
   nir_def *narrow = base == nir_type_float ? nir_f2f16(b, &intr->def) : nir_u2u16(b, &intr->def);
   nir_def_rewrite_uses_after(&intr->def, narrow, narrow->parent_instr);
   return true;
}

static void
widen_fs_flat_inputs16(nir_shader *nir)
{
   if (nir->info.stage != MESA_SHADER_FRAGMENT)
      return;
   if (!nir_shader_intrinsics_pass(nir, widen_load_input16, nir_metadata_control_flow, NULL))
      return;
   nir_remove_dead_derefs(nir);   /* (as widen_vs_outputs16, before a type changes) */
   nir_foreach_shader_in_variable(var, nir) {
      if (var->data.interpolation == INTERP_MODE_FLAT)
         widen_var_type16(var);
   }
}

/*
 * (2026-12-10, W11) HELPER INVOCATIONS FOR A FRAGMENT STAGE THAT TAKES DERIVATIVES. ir3 asks the a6xx for helper
 * invocations (SP_FS_CTRL_REG0 PIXLODENABLE, "enable helper invocations", and LODPIXMASK: need_pixlod,
 * need_full_quad) only when shader_info.fs.needs_quad_helper_invocations says so, and nir_shader_gather_info, which
 * sets it, never runs on this road. So no Metal fragment stage had helpers: in a quad a primitive covers only in
 * part, the implicit LOD of sample() and dfdx/dfdy come from lanes that never ran. LocalSend's rotated, mipmapped
 * logo: faint lines along the image quad's edges and its diagonal, those pixels sampled from the 1x1 level (alpha
 * 0.22, the image's mean alpha: (191,225,223) over the page's (244,251,248)). This sets the one field as
 * nir_gather_info would, for a texture instruction with an implicit derivative or a ddx/ddy.
 * HAKIOS_AIR_QUAD_HELPERS=1 (boot-arg metal_quad_helpers=1).
 */
static bool
fs_takes_derivatives(nir_shader *nir)
{
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_tex) {
               if (nir_tex_instr_has_implicit_derivative(nir_instr_as_tex(instr)))
                  return true;
               continue;
            }
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            switch (nir_instr_as_intrinsic(instr)->intrinsic) {
            case nir_intrinsic_ddx:
            case nir_intrinsic_ddx_fine:
            case nir_intrinsic_ddx_coarse:
            case nir_intrinsic_ddy:
            case nir_intrinsic_ddy_fine:
            case nir_intrinsic_ddy_coarse:
               return true;
            default:
               break;
            }
         }
      }
   }
   return false;
}

/*
 * (2026-12-23) metal_loop_cap=N (HAKIOS_AIR_LOOP_CAP=N, 1 = 1024; a diagnostic, off by default): EVERY LOOP OF A
 * SHADER LEFT AFTER N TURNS IN ALL -- Yamanote Rush's GPU hang. Its hang reports (RBBM_STATUS 0xe59485 / 0xe594a5,
 * runs 041111 and 051445) have the shader processors, HLSQ, VPC, VFD and RB busy and the texture unit, UCHE, VBIF,
 * CCU and 2D engine idle: a shader turning without touching memory, and never a fault. 5 of the game's 67 modules
 * loop at all, both YR/Toon variants among them, and theirs is URP's Forward+ extra-light loop (ClusterNext), which
 * ends only when the zbin header it reads is sane: a header whose top 16 bits are 0xffe0 or more never ends it. One
 * counter for the whole invocation, so that nested loops leave too (each the next time round): N turns plus the
 * depth at most. A capped pixel's picture is wrong (the lights it had left), but the frame ends and the GPU is not
 * reset. After air_to_nir's cache on disk (air_metal.c translate_disk), so no key changes; ir3's own key is the
 * final NIR's.
 */
static unsigned
loop_cap(void)
{
   static int cap = -1;

   if (cap < 0) {
      const char *e = getenv("HAKIOS_AIR_LOOP_CAP");
      long v = e ? strtol(e, NULL, 0) : 0;
      cap = v <= 0 ? 0 : v == 1 ? 1024 : v > (1l << 24) ? (1 << 24) : (int)v;
   }
   return (unsigned)cap;
}

/*
 * The shader is in SSA form here, so a new way out of a loop needs care: the loop is first put in LCSSA form (every
 * value of the loop used after it goes through a phi in the block after it), then the early exit gives each of those
 * phis an undefined value for its own edge -- what a capped pixel computes after the loop is garbage, which is the
 * point; every other pixel's values are what they were. Inner loops first.
 */
static bool
cap_loops_in(nir_builder *b, nir_function_impl *impl, struct exec_list *list, nir_variable *count, unsigned cap)
{
   bool progress = false;

   foreach_list_typed(nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         progress |= cap_loops_in(b, impl, &nif->then_list, count, cap);
         progress |= cap_loops_in(b, impl, &nif->else_list, count, cap);
      } else if (node->type == nir_cf_node_loop) {
         nir_loop *loop = nir_cf_node_as_loop(node);
         progress |= cap_loops_in(b, impl, &loop->body, count, cap);
         if (nir_loop_has_continue_construct(loop))
            continue;   /* (nir_convert_loop_to_lcssa takes none; the translator makes none) */
         nir_convert_loop_to_lcssa(loop);
         /* at the top of the body, which every turn passes, after its phis */
         b->cursor = nir_after_phis(nir_loop_first_block(loop));
         nir_def *n = nir_iadd_imm(b, nir_load_var(b, count), 1);
         nir_store_var(b, count, n, 0x1);
         nir_push_if(b, nir_uge(b, n, nir_imm_int(b, (int)cap)));
         nir_jump(b, nir_jump_break);
         nir_block *exit = nir_cursor_current_block(b->cursor);
         nir_pop_if(b, NULL);
         nir_block *after = nir_cf_node_as_block(nir_cf_node_next(&loop->cf_node));
         nir_foreach_phi(phi, after) {
            nir_builder u = nir_builder_at(nir_before_impl(impl));
            nir_def *undef = nir_undef(&u, phi->def.num_components, phi->def.bit_size);
            nir_phi_src *src = nir_phi_instr_add_src(phi, exit, undef);
            list_addtail(&src->src.use_link, &undef->uses);   /* (the phi is in the shader already) */
         }
         nir_metadata_preserve(impl, nir_metadata_none);   /* (the next loop's LCSSA wants fresh block indices) */
         progress = true;
      }
   }
   return progress;
}

static bool
cap_loops(nir_shader *nir, unsigned cap)
{
   bool progress = false;

   nir_foreach_function_impl(impl, nir) {
      nir_builder b = nir_builder_create(impl);
      nir_variable *count = nir_local_variable_create(impl, glsl_uint_type(), "hakios_loop_cap");

      b.cursor = nir_before_impl(impl);
      nir_store_var(&b, count, nir_imm_int(&b, 0), 0x1);
      if (cap_loops_in(&b, impl, &impl->body, count, cap))
         progress = true;
      nir_metadata_preserve(impl, nir_metadata_none);
   }
   return progress;
}

void
air_finalize_for_gallium(nir_shader *nir, bool fs_position_is_sysval, bool base_group)
{
   air_finalize_for_gallium_io(nir, fs_position_is_sysval, base_group, true);
}

/* (12-09, W9 A4) lower_io false: the I/O left as variables, for llvmpipe (the PC's bench), which takes varyings as
 * variables and has no load_barycentric_* / load_interpolated_input (upstream common e72c3edd's finalize_for_gallium
 * skips nir_lower_io for it too). Every other caller -- freedreno on the phone, the PC's ir3_compiler -- comes in
 * through air_finalize_for_gallium above and gets what it always got. */
void
air_finalize_for_gallium_io(nir_shader *nir, bool fs_position_is_sysval, bool base_group, bool lower_io)
{
   NIR_PASS(_, nir, scratch_to_local_array);
   if (loop_cap()) {                    /* (2026-12-23, metal_loop_cap=N: above) */
      NIR_PASS(_, nir, cap_loops, loop_cap());
      NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   }
   /* A fragment shader's [[position]]: the frontend hands it over as a system-value
    * variable, because that is the one form both of the drivers behind this library can
    * be served from (the long version is beside air.position in air_to_nir.c and in
    * docs/metal.md 10.28). freedreno sets pipe_caps.fs_position_is_sysval and wants the
    * intrinsic; softpipe does not set it and reads (0,0,0,0) from the intrinsic, because
    * nothing fills TGSI's system values for a fragment shader. For such a screen the
    * variable becomes an input varying here -- and then needs a driver_location, which
    * nothing else would give it.
    */
   if (nir->info.stage == MESA_SHADER_FRAGMENT && !fs_position_is_sysval) {
      static const struct nir_lower_sysvals_to_varyings_options pos_opts = {
         .frag_coord = true,
      };
      if (nir_lower_sysvals_to_varyings(nir, &pos_opts)) {
         nir_foreach_shader_in_variable(var, nir)
            if (var->data.location == VARYING_SLOT_POS)
               var->data.driver_location = nir->num_inputs++;
      }
   }
   /* (the K40's, 11-17) [[point_coord]] on the GPU: ir3 has no load_point_coord ("Unhandled intrinsic", SpriteKit's
    * PointSprite_FragFunc, VFX's sprite and particle fragment shaders, in the PC's debug ir3) and takes the point's
    * coordinate as the input at VARYING_SLOT_PNTC, which freedreno has the rasterizer write for every fragment of a
    * point (ir3_point_sprite: PNTC is always replaced; the origin at the top left, Metal's as GL's default). The
    * frontend emits load_point_coord itself, not a system-value variable, so this is its own small pass:
    * nir_lower_sysvals_to_varyings rewrites only variables (round b84). */
   if (nir->info.stage == MESA_SHADER_FRAGMENT && fs_position_is_sysval) {
      struct pntc_lowering st = { .nir = nir };
      nir_shader_intrinsics_pass(nir, lower_point_coord, nir_metadata_control_flow, &st);
   }
   NIR_PASS(_, nir, nir_lower_system_values);
   /* An options struct of all-false and not NULL, which are not the same thing here and
    * the difference is a trap. nir_lower_system_values *introduces*
    * load_base_workgroup_id when it lowers SYSTEM_VALUE_WORKGROUP_ID, and the only
    * thing that removes it again is
    *
    *     if (options && !options->has_base_workgroup_id)
    *        return nir_imm_zero(...);
    *
    * so NULL reads as "the driver has base workgroup ids" -- the opposite of what is
    * wanted -- and the intrinsic survives into the backend. With softpipe that is an
    * assertion in nir_to_tgsi rather than a message, and it stopped every kernel that
    * asks for its workgroup id. Zero is also the right answer here: rwa_dispatch
    * launches its grid from the origin, as Metal's own dispatch does.
    */
   static const nir_lower_compute_system_values_options cs_options = { 0 };
   /* (the K40's, 11-17) and on the GPU (not softpipe: nir_to_tgsi has no base) a kernel's load_base_workgroup_id is
    * kept, for ir3's base_group driver param: thread_position_in_grid's thread offset (air_to_nir.c), Gallium's
    * grid_base, which rwa_dispatch_base sets for the pieces of a grid that does not divide into its threadgroups and
    * every other dispatch leaves zero. Nothing else reads it: the translator makes no load_global_invocation_id. */
   static const nir_lower_compute_system_values_options cs_options_base = { .has_base_workgroup_id = true };
   NIR_PASS(_, nir, nir_lower_compute_system_values, base_group ? &cs_options_base : &cs_options);
   /*
    * nir_lower_io_use_interpolated_input_intrinsics, and WITHOUT it every varying this
    * library drew was FLAT on the Adreno while softpipe interpolated it -- the mistake
    * that looked like a vertically flipped picture for three boots (docs/metal.md 10.26,
    * 10.32). Mesa's own comment on the flag says why: without it nir_lower_io "generates
    * regular load_input intrinsics and interpolation information must be inferred from
    * the list of input nir_variables", and the two consumers infer it from different
    * places. nir_to_tgsi reads each FS input's variable (INTERP_MODE_SMOOTH, as the
    * frontend sets it); ir3's setup_input does `so->inputs[n].flat = !coord` and builds
    * `coord` only for load_interpolated_input, so a plain load_input is flat.
    *
    * Nothing caught it because the only draws whose varying VARIES are Apple's
    * texturedVertex2D/3D feeding texturedFragment*: the generated vertex stage hands
    * every vertex the same texture coordinate (RWA_TEX_* in air_metal.c), and over a
    * constant flat and smooth are the same number.
    */
   /*
    * (the K40's, 11-17) A VERTEX STAGE'S OUTPUTS NUMBERED BY SLOT, position first -- the long black Flutter launch. The
    * translator numbered them in the order of the Metal output struct, and SPIRV-Cross (Impeller's shaders) puts the
    * position LAST, after the varyings: uv 0, colour 1, position 2. ir3 files an output at outputs[driver_location],
    * and the variant it builds for freedreno's hardware binning pass drops the varyings, leaving outputs[0] and [1]
    * empty -- and an empty entry reads as slot 0, which IS VARYING_SLOT_POS, at register r0.x. ir3_find_output_regid
    * then hands the binning pass that register for the position, every primitive lands somewhere else, every bin is
    * empty and every draw of the batch is skipped: Flutter's whole frame lost whenever freedreno rendered it in tiles
    * with binning (the old road's ~1 launch in 4, the tile resolve's every one; rounds b16-b32, System Check
    * metal.msaa.vsout: "position first: drawn; position last: LOST"). Mesa's own frontends number by slot, which is
    * what this asks for: nir_assign_io_var_locations sorts by location, so the built-ins come before VAR0. The
    * fragment stage is linked to the vertex stage by slot, not by these numbers.
    */
   if (out_once_enabled() && outputs_stored_twice(nir)) {
      /* (11-27) outputs_stored_twice above: temporaries, copied out once at the end */
      NIR_PASS(_, nir, nir_lower_io_to_temporaries, nir_shader_get_entrypoint(nir), true, false);
      NIR_PASS(_, nir, nir_lower_global_vars_to_local);
      NIR_PASS(_, nir, nir_split_var_copies);
      NIR_PASS(_, nir, nir_lower_var_copies);
      NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   }
   if (nir->info.stage == MESA_SHADER_VERTEX)
      nir_assign_io_var_locations(nir, nir_var_shader_out, &nir->num_outputs, MESA_SHADER_VERTEX);
   if (lower_io)
      NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
               type_size_vec4, nir_lower_io_use_interpolated_input_intrinsics);
   /* (W11) both above their definitions: off unless the runtime sets the variable */
   if (lower_io && env_on("HAKIOS_AIR_VS_OUT32")) {
      widen_vs_outputs16(nir);
      widen_fs_flat_inputs16(nir);   /* (2026-12-22: the fragment side of the same widening) */
   }
   if (nir->info.stage == MESA_SHADER_FRAGMENT && env_on("HAKIOS_AIR_QUAD_HELPERS") && fs_takes_derivatives(nir))
      nir->info.fs.needs_quad_helper_invocations = true;
}
