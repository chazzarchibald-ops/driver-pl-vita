# PS Vita build of the Xita-style Driver: Parallel Lines (retail) port: the Xita-lifted game, Xita's kernel
# translator and D3D/DirectSound HLE (with the DPL additions, XV_GAME_DPL), the DPL Vita OS layer and entry.
# GPL-3.0 (it builds Xita's code). Out: build/dplr.vpk (title DPLR00001, data in ux0:data/DPLR/).
#
#   vita\build.bat      (VitaSDK at %VITASDK% or C:\vitasdk; Ninja)
cmake_minimum_required(VERSION 3.20)
if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    if(DEFINED ENV{VITASDK})
        set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
    else()
        message(FATAL_ERROR "Set VITASDK (C:/vitasdk) or pass CMAKE_TOOLCHAIN_FILE")
    endif()
endif()
project(dplr_vita C)
include("${VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "Driver PL Vita")
set(VITA_TITLEID  "DPLR00001")
set(VITA_VERSION  "00.91")   # port (12-26): release 0.9.1

get_filename_component(XR "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(X "${XR}/xita")
set(R "${X}/recomp")
# DPL_GEN_DIR: where the generated game code comes from (code_*.c, xv_fn_table.c, xv_recomp_protos.h,
# xv_stubs_default.c) - xita/recomp, or a separate set for a profiling build (tools/regen.py --dest=... --prof-funcs);
# its protos header is found first, the runtime's own files stay in xita/recomp
set(DPL_GEN_DIR "${R}" CACHE PATH "the generated game code (default xita/recomp)")
set(G "${DPL_GEN_DIR}")
# r265: the GPU-backend session's own builds (its build dir, e.g. vita/build_g): DPL_RENDER_SRC = a staged copy of the
# renderer instead of dpl/dpl_render_vgl.c, DPL_EXTRA_SRC = its new files (a ;-list). Defaults: the port's own.
set(DPL_RENDER_SRC "${XR}/dpl/dpl_render_vgl.c" CACHE FILEPATH "the renderer source (default dpl/dpl_render_vgl.c)")
set(DPL_EXTRA_SRC "" CACHE STRING "extra sources for xita_sys (default none)")

# Xita's flags (its Makefile's RECOMP_CFLAGS: -O2, Thumb-2, NEON, no strict aliasing), plus
# -fno-short-enums: the toolchain sizes enums by their values otherwise, and the vitaGL/FFmpeg builds this
# port links later use 4-byte enums. -fwrapv: x86 arithmetic wraps.
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -std=gnu11 -O2 -mthumb -mcpu=cortex-a9 -mfpu=neon -fno-strict-aliasing -fno-short-enums -fwrapv -w")
set(CMAKE_C_FLAGS_RELEASE "")
# C3 HOT-CODE LAYOUT (port, 11-17; v1 = compiler flags + a section order only, no source attributes: the generated bodies
# are hash-pinned). -DDPL_C3_LAYOUT=ON: every C source with -ffunction-sections (in CMAKE_C_FLAGS, so the per-file
# COMPILE_OPTIONS below - the -ffp-contract=off and -g sets, the -Os and -include appends - come after it and never drop
# it), and the link with ld's --section-ordering-file=DPL_C3_ORDER (after the link options below): the listed functions
# first in .text, in that order (the draw core's, the render thread's, the game fiber's, the audio thread's; made from the
# R426 VM profiles). OFF (the default): nothing is added, every compile and link command stays as it was. A separate
# build folder only (vita/build_c3), until a device A/B says otherwise.
option(DPL_C3_LAYOUT "C3 hot-code layout: -ffunction-sections + an ld section order (separate build folder)" OFF)
if(DPL_C3_LAYOUT)
    set(DPL_C3_ORDER "${CMAKE_CURRENT_SOURCE_DIR}/c3_order.txt" CACHE FILEPATH "C3: the ld --section-ordering-file")
    if(NOT EXISTS "${DPL_C3_ORDER}")
        message(FATAL_ERROR "DPL_C3_LAYOUT=ON: the section order ${DPL_C3_ORDER} not found")
    endif()
    string(APPEND CMAKE_C_FLAGS " -ffunction-sections")
    message(STATUS "DPL_C3_LAYOUT=ON: -ffunction-sections, section order ${DPL_C3_ORDER}")
endif()
add_compile_definitions(XV_GAME_DPL)
# FFmpeg with only the Bink parts (LGPL 2.1+), the prototype's Vita build (its tx_template.c tables capped)
set(FFMPEG "${XR}/../third_party/ffmpeg/bink-vita-r479")   # R479: bink-vita with the build folder's name taken out of its strings (kit_r479/mk_xbe.py); the code is the same
# R442 (port, 11-15; the user: "have everything run independent of it"): no vitaGL at all. The port's own GXM layer
# (dpl/gxm/xgl_*.c, since r276/r278) is the only GPU layer; its GL names come from dpl/gxm/xgl_gl.h (gxm33), so the build
# no longer needs third_party/vitagl-xita (neither its library nor its header). The DPL_NO_VITAGL=OFF fallback is gone.
# r276: DPL_NO_VITAGL=ON (the GPU-backend session's hand-off gxm2): the port's own GXM layer (dpl/gxm/xgl_*.c, its GL
# subset) linked instead of libvitaGL.a; vitaGL's headers, vitashark and the Cg compiler stay. Check after linking:
# nm dplr_vita | grep -c " scene_reset$" = 0 (no vitaGL code in). r278: default ON (the user, 2026-10-21: the own
# layer for every build); vitaGL only as the fallback build dir vita/build_v (-DDPL_NO_VITAGL=OFF).
# r281: the profiling build (build_p) samples per host thread - core 0, the region (draw passes), the tick
# (xita/recomp/xv_prof_threads.h, xv_funchist.c); needs the prof generated set (DPL_GEN_DIR .../recomp_prof)
option(DPL_PROF_THREADS "the sampling profiler per host thread (profiling build only)" OFF)
if(DPL_PROF_THREADS)
    add_compile_definitions(XV_PROF_THREADS=1)
endif()
# r310: the inline layout (the user's plan, CORE0_OFFLOAD_PLAN.md): the draw passes on core 0 by default (DRAW PASSES =
# game thread, its own menu key), a third dpl_par worker on the freed core 2 - the "i" builds (scratchpad build_i.bat)
option(DPL_LAYOUT_INLINE "draw passes on core 0, a third worker on core 2 (the inline-layout build)" OFF)
if(DPL_LAYOUT_INLINE)
    add_compile_definitions(DPL_LAYOUT_INLINE=1)
endif()
set(DPL_GL_SRC ${XR}/dpl/gxm/xgl_core.c ${XR}/dpl/gxm/xgl_tex.c ${XR}/dpl/gxm/xgl_prog.c ${XR}/dpl/gxm/xgl_draw.c
    ${XR}/dpl/gxm/xgl_shaderpack.c)   # r279 (gxm3): the shader pack, private eboots only
if(NOT EXISTS "${FFMPEG}/lib/libavcodec.a")
    message(FATAL_ERROR "${FFMPEG}/lib/libavcodec.a not found (the prototype's tools/build_ffmpeg_bink_vita.bat)")
endif()
include_directories("${CMAKE_CURRENT_SOURCE_DIR}" "${G}" "${R}" "${R}/kernel" "${X}" "${X}/runtime" "${XR}/dpl" "${FFMPEG}/include")

file(GLOB GUEST_SRCS CONFIGURE_DEPENDS "${G}/code_*.c")
add_library(dpl_guest STATIC ${GUEST_SRCS} "${G}/xv_fn_table.c")
# The generated game code's optimisation level (after CMAKE_C_FLAGS' -O2, so it wins). Measured 2026-10-15:
# -Os (code 30% smaller) made the game code ~30% slower in a mission, so the instruction cache is not the
# limit; -O2 stays.
set(DPL_GUEST_OPT "-O2" CACHE STRING "optimisation flag for the generated game code")
target_compile_options(dpl_guest PRIVATE ${DPL_GUEST_OPT})
# VEHICLE JOB SPAN BUILD (PH-11, 12-11): dpl_radd_native_hle.c compiled once more as the parts' builder. A library of its own, linked after dpl_guest and in no
# order file row, so its 188 KB lie behind everything else and move nothing (the ruled form of 11-27, kept for the span file).
add_library(dpl_span STATIC ${XR}/dpl/decomp/dpl_radd_span_hle.c ${XR}/dpl/decomp/dpl_radd_hand_hle.c)
# -DDPL_GEN_FASTMEM=ON: the generated code's x87 / SSE operands through its own local bases (xv_x86rt.h, XV_GEN_FASTMEM; M3 11-11,
# plan A5 item 6; item 5, the image float constants, was dropped). Generated code only: the define must not reach decomp or port files.
# 11-13 (R441, coordinator): default ON - device ABA R437 / R437F (profiler off) found no fps change and no new [fail] or fault,
# and it takes work off core 0 (-1.1 % instructions, -8,140 spills). First bisect step for an unexplained device problem:
# -DDPL_GEN_FASTMEM=OFF. The boot line says "(FASTMEM on)" (DPL_FASTMEM_BUILD on dpl_main.c only).
option(DPL_GEN_FASTMEM "generated code: x87 / SSE operands via local bases" ON)
if(DPL_GEN_FASTMEM)
    target_compile_definitions(dpl_guest PRIVATE XV_GEN_FASTMEM)
    set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/dpl_main.c" APPEND PROPERTY COMPILE_DEFINITIONS DPL_FASTMEM_BUILD=1)
endif()
# -DDPL_STACK_CHECK=ON: the --stack-fast code compares each stack access with the page-table walk and logs
# a mismatch ("[stack]" lines, xv_stack_check), using the walked pointer - a validation build.
option(DPL_STACK_CHECK "validate the generated code's stack fast path" OFF)
if(DPL_STACK_CHECK)
    target_compile_definitions(dpl_guest PRIVATE XV_STACK_CHECK)
endif()
# TICK THREAD ON (Phase 4, the coordinator's mode 2): each context its own page table (xctx.xpt) - the regen must also
# have used --ctx-xpt for the profile's image_live_pages. DPL_CHECKED: the guest address policy with write stamps
# (XV_CHECK_GUEST_ADDRESS), the tick snapshot's learning source (dpl_tick.c) - a slower measurement build.
# DPL_STAMP_WRITES: the same write stamps without the checked policy (XV_STAMP_WRITES) - the learning source at
# release speed. DPL_SNAP_POOL_MB: the snapshot's shadow pool (dpl_main.c; 0 = none, mode 2 then runs SYNC).
option(DPL_CTX_XPT "per-context page tables (TICK THREAD ON)" OFF)
option(DPL_CHECKED "checked guest addresses + write stamps (the tick snapshot's learning)" OFF)
option(DPL_STAMP_WRITES "write stamps only, release translation (the tick snapshot's learning)" OFF)
set(DPL_SNAP_POOL_MB 8 CACHE STRING "tick snapshot / per-context private page pool in MB (0 none; r284: 8)")
if(DPL_CTX_XPT)
    add_compile_definitions(XV_CTX_XPT)
endif()
if(DPL_CHECKED)
    add_compile_definitions(XV_CHECK_GUEST_ADDRESS)
elseif(DPL_STAMP_WRITES)
    add_compile_definitions(XV_STAMP_WRITES)
endif()
# r285: the M3 experiment's copy-on-first-write store check (experiments/m3_snapshot; xv_x86rt.h xv_cow_gw, the
# generator's per-file X_GW): every table store compares its entry with the context's cow (0 everywhere here: the
# check's cost on core 0). Needs DPL_CTX_XPT and dpl/dpl_cow.c in DPL_EXTRA_SRC (scratchpad build_c.bat).
option(DPL_COW_CHECK "copy-on-first-write store check (an experiment build)" OFF)
if(DPL_COW_CHECK)
    add_compile_definitions(XV_COW_CHECK)
endif()
add_compile_definitions(DPL_SNAP_POOL_MB=${DPL_SNAP_POOL_MB})
# r288 (gxm6): the RENDER THREAD PROFILER's default (dpl_gxm_prof; its clock reads cost ~2 ms a frame on the draw core):
# 1 here, and the release dir vita/build is configured with -DDPL_GXM_PROF_DEFAULT=0; the menu row follows the build
set(DPL_GXM_PROF_DEFAULT 1 CACHE STRING "render-thread profiler on at boot (1) or off (0)")
add_compile_definitions(DPL_GXM_PROF_DEFAULT=${DPL_GXM_PROF_DEFAULT})

# r311: M7 option 2's AI-mode copies (experiments/m7_ai_core/option2_v2/gen_port, generated by mk_m7_ai.py --port; never
# edited): their headers next to them and in dpl/decomp (the driver's dpl_m7_ai*.h, dpl_guest.h, dpl_crt_x87.h, ...)
file(GLOB DPL_M7AI_SRCS CONFIGURE_DEPENDS "${XR}/dpl/m7ai/*.c")
set_source_files_properties(${DPL_M7AI_SRCS} PROPERTIES INCLUDE_DIRECTORIES "${XR}/dpl/decomp;${XR}/dpl/m7ai")
# r3xx (recchain tick2w): group G's logging-mode copies (dpl/g: worker_gen gen/g_port_ext) and the physics job's
# job-mode copies (dpl/pj: gen/pj_port), generated by M7's mk_m7_ai.py --port, never edited; their runtimes and the
# drivers in dpl/decomp (dpl_g.c, dpl_pj.c, dpl_tick2w.c), the platform dpl/dpl_tick2w_port.c
file(GLOB DPL_T2G_SRCS CONFIGURE_DEPENDS "${XR}/dpl/g/*.c")
file(GLOB DPL_T2PJ_SRCS CONFIGURE_DEPENDS "${XR}/dpl/pj/*.c")
set_source_files_properties(${DPL_T2G_SRCS} PROPERTIES INCLUDE_DIRECTORIES "${XR}/dpl/decomp;${XR}/dpl/g")
set_source_files_properties(${DPL_T2PJ_SRCS} PROPERTIES INCLUDE_DIRECTORIES "${XR}/dpl/decomp;${XR}/dpl/pj")
set(DPL_T2W_SRCS ${XR}/dpl/decomp/dpl_tick2w.c ${XR}/dpl/decomp/dpl_g.c ${XR}/dpl/decomp/dpl_pj.c ${DPL_T2G_SRCS} ${DPL_T2PJ_SRCS})
# R443 (port, 11-15): GXM OWNER CHECK (dpl/dpl_gxmown.c; menu DEBUG row, default OFF, not saved): the GXM calls made off
# the render thread, logged once per call site. Its wraps (after the link options below) send each entry there through
# the file's trampoline: with the row off one load + branch a call, still ~0.1 ms a frame on core 1 - so this option is
# OFF by default and only the diagnostic eboot passes -DDPL_GXM_OWNER=ON (write the value in the run's notes; such a
# build logs "[gxm] owner: GXM OWNER CHECK linked (38 entries wrapped), ..." once at boot). OFF: neither the file nor the
# wraps, so nothing names a __real_sceGxm*, and the menu row is not offered.
# R443 (port, 11-15): it is a cached option - a build folder configured once with ON stays ON at every later configure
# that does not name it (CMakeCache.txt) - so pass -DDPL_GXM_OWNER=ON or -DDPL_GXM_OWNER=OFF explicitly at every
# configure and record the value with the run. An ON configure prints the warning below.
option(DPL_GXM_OWNER "GXM OWNER CHECK: the GXM entries through dpl/dpl_gxmown.c's wraps (diagnostic eboot only)" OFF)
if(DPL_GXM_OWNER)
    message(WARNING "DPL_GXM_OWNER=ON: diagnostic build (GXM owner trampolines linked, ~0.1 ms a frame on core 1)")
    set(DPL_GXMOWN_SRC ${XR}/dpl/dpl_gxmown.c)
else()
    set(DPL_GXMOWN_SRC "")
endif()
# M7-6 (12-17, BA182): the AI-mode copies in their own archive, linked whole AFTER the game's own libraries, so ld's
# default rules place them after all other game code (never called with dpl_m7_ai_lag 0; inside xita_sys they sat amid
# hot code: R468 rig, refreshed copies 3070 veneers in xita_sys -> 2566 placed here). Same flags as xita_sys.
add_library(dpl_m7ai STATIC ${DPL_M7AI_SRCS})
# M4 (12-24, ADD96 BA416): NEAR CARS IN THE CAR JOB: the driver and the job's own compiled copies of the slot's code (dpl/nearjob, generated:
# mk_njc.py; never edited), in an archive of their own after the game's (as dpl_m7ai). A copy includes the shipped source again under njc_ names
# on the job's page table (XV_CTX_XPT for these files alone); -fwhole-program drops what the job's set does not reach.
file(GLOB DPL_NEARJOB_SRCS CONFIGURE_DEPENDS "${XR}/dpl/nearjob/*.c")
file(GLOB DPL_NJC_SRCS CONFIGURE_DEPENDS "${XR}/dpl/nearjob/njc_dpl_*.c" "${XR}/dpl/nearjob/njc_lifted.c" "${XR}/dpl/nearjob/njc_xv_x86rt.c")
add_library(dpl_nearjob STATIC ${DPL_NEARJOB_SRCS})
target_include_directories(dpl_nearjob PRIVATE "${XR}/dpl/nearjob" "${XR}/dpl/decomp" "${XR}")
target_compile_options(dpl_nearjob PRIVATE -ffp-contract=off)
set_source_files_properties(${DPL_NJC_SRCS} PROPERTIES COMPILE_OPTIONS "-fwhole-program;-fno-section-anchors;-fno-ipa-cp-clone;-include;njc_pre.h")
set_property(SOURCE ${DPL_NEARJOB_SRCS} APPEND PROPERTY COMPILE_DEFINITIONS XV_MARK_ROWS_OFF=1)
set_property(SOURCE "${XR}/dpl/nearjob/njc_dpl_vehpart_hle.c" APPEND PROPERTY COMPILE_DEFINITIONS DPL_PROBE_TIMING)   # (as dpl_vehpart_hle.c)
set_property(SOURCE "${XR}/dpl/nearjob/njc_lifted.c" APPEND PROPERTY COMPILE_DEFINITIONS XV_GEN_FASTMEM)   # (as dpl_guest)
add_library(xita_sys STATIC
    ${R}/xv_x86rt.c ${R}/xv_funchist.c ${R}/xv_phase.c ${R}/xv_trace_stub.c
    ${R}/kernel/xk_mem.c ${R}/kernel/xk_rtl.c ${R}/kernel/xk_file.c ${R}/kernel/xk_thread.c ${R}/kernel/xk_failwatch.c
    ${R}/kernel/xk_xapi.c ${R}/kernel/xd3d.c ${R}/kernel/xk_diag_poll.c ${R}/kernel/xk_audio.c
    ${R}/kernel/xk_crypto.c
    # DPL's Bink calls through FFmpeg (the profile's function_overrides)
    ${XR}/dpl/dpl_bink_hle.c ${XR}/dpl/dpl_movie.c ${XR}/dpl/dpl_wma.c ${XR}/dpl/dpl_wma_hle.c ${XR}/dpl/dpl_proto_files.c
    ${XR}/dpl/dpl_lod_hle.c ${XR}/dpl/dpl_par.c ${XR}/dpl/dpl_vmprof.c   # dpl_par.c: the worker pool for the decomp handlers' parallel parts
    ${XR}/dpl/dpl_mmu_debug.c   # r376 K5a-c (Material): WRITE WATCH / IMAGE GUARD / STACK LOW WATER
    ${XR}/dpl/dpl_crash.c   # r374 K5d: the kubridge data-abort handler + its hook chain
    ${XR}/dpl/dpl_pmu.c   # r379: PMU COUNTERS (bythos14's libperf, loaded at boot when the saved row is on)
    ${XR}/dpl/dpl_asyncrd.c   # r391 (material): ASYNC ARCHIVE READS
    ${XR}/dpl/dpl_jobs.c   # r338: the jobs' handoffs (spin, then sleep), the job threads' priorities, the NEON page copy / compare, JOB BENCH
    # hand-written C for lifted game functions, verified on the PC against the lift (decomp session;
    # a snapshot in dpl/decomp, see SNAPSHOT.txt): added batch by batch with their profile entries
    ${XR}/dpl/decomp/dpl_obb_hle.c ${XR}/dpl/decomp/dpl_sort_hle.c ${XR}/dpl/decomp/dpl_quad_hle.c
    ${XR}/dpl/decomp/dpl_math_hle.c ${XR}/dpl/decomp/dpl_rstate_hle.c ${XR}/dpl/decomp/dpl_setup_fast_hle.c ${XR}/dpl/decomp/dpl_draw_hle.c ${XR}/dpl/decomp/dpl_buffer_hle.c
    ${XR}/dpl/decomp/dpl_xform_hle.c ${XR}/dpl/decomp/dpl_effect_hle.c ${XR}/dpl/decomp/dpl_alloc_hle.c
    ${XR}/dpl/decomp/dpl_state_hle.c ${XR}/dpl/decomp/dpl_shader_hle.c ${XR}/dpl/decomp/dpl_frame_hle.c
    ${XR}/dpl/decomp/dpl_drawconst_hle.c ${XR}/dpl/decomp/dpl_drawcall_hle.c ${XR}/dpl/decomp/dpl_material_n14_hle.c   # R449: N14 decomp half (forward_n14_r450; inert, dpl_matdefer = 0)
    ${XR}/dpl/decomp/dpl_drawrun_hle.c ${XR}/dpl/decomp/dpl_member_rows_hle.c ${XR}/dpl/decomp/dpl_mainloop_hle.c ${XR}/dpl/decomp/dpl_cull_hle.c
    ${XR}/dpl/decomp/dpl_radd_native_hle.c   # r297 (recchain 20): the batch cull's record adds as native C
    ${XR}/dpl/decomp/dpl_shadow_dist_hle.c   # R458 (11-27): SHADOW DISTANCE v2 (forward_sd_1125), beside the radd: BL range in C3
    ${XR}/dpl/decomp/dpl_drwrap_hle.c ${XR}/dpl/decomp/dpl_drbegin_hle.c   # r301 (physics DR): drawrun's wrappers / begin native (DR WRAPPERS / DR BEGIN)
    ${XR}/dpl/decomp/dpl_physics_agentpar.c   # r301 (physics): the traffic agents' walk 0x44760 on typed parts (AGENTS PAR)
    ${XR}/dpl/decomp/dpl_vehloop_par_hle.c   # r301 (recchain 22 + 23): the vehicle loop on typed parts (VEH PAR / VEH PAR JOBS)
    ${XR}/dpl/decomp/dpl_vehlaterows_hle.c   # VEHICLE JOB LATE JOIN (P2): its 7 rows, timed copies with the gates (dpl_vehlate.h beside it)
    ${XR}/dpl/decomp/dpl_recchain_box_hle.c ${XR}/dpl/decomp/dpl_recchain_int_hle.c ${XR}/dpl/decomp/dpl_grpsolve_hle.c ${XR}/dpl/decomp/dpl_cntsolve_hle.c ${XR}/dpl/decomp/dpl_solver_hle.c ${XR}/dpl/decomp/dpl_matswitch_hle.c ${XR}/dpl/decomp/dpl_material_matswitch_hle.c ${XR}/dpl/decomp/dpl_m6_occ_hle.c ${XR}/dpl/decomp/dpl_boxes_hle.c ${XR}/dpl/decomp/dpl_motion_hle.c   # r304 (recchain 25 + 26): the box chain and the world step's integration typed; E1 (recchain, 11-10): its group solve typed; E2: its contact solve typed
    ${XR}/dpl/decomp/dpl_partmarks.c ${XR}/dpl/decomp/dpl_material_entitypar.c ${XR}/dpl/decomp/dpl_material_entcallee_hle.c ${XR}/dpl/decomp/dpl_material_pm_crt.c ${XR}/dpl/decomp/dpl_material_pm_d3dx.c ${XR}/dpl/decomp/dpl_material_pm_entcallee.c ${XR}/dpl/decomp/dpl_material_pm_entity.c ${XR}/dpl/decomp/dpl_material_pm_guards.c ${XR}/dpl/decomp/dpl_material_pm_lamps.c ${XR}/dpl/decomp/dpl_material_pm_query.c ${XR}/dpl/decomp/dpl_material_pm_queryinto.c ${XR}/dpl/decomp/dpl_material_pm_tick.c ${XR}/dpl/decomp/dpl_material_pm_vehpart.c   # r304 (material, INTEGRATION 60): the entity loop on typed parts (ENTITY PAR) + its part-mode copies
    ${XR}/dpl/decomp/dpl_m6_ground.c ${XR}/dpl/decomp/dpl_m6_oncecull.c ${XR}/dpl/decomp/dpl_m6_rows_hle.c ${XR}/dpl/decomp/dpl_m6_pairs_hle.c ${XR}/dpl/decomp/dpl_m6_csound_hle.c ${XR}/dpl/decomp/dpl_m6_keysearch_hle.c ${XR}/dpl/decomp/dpl_m6_viewrec_hle.c ${XR}/dpl/decomp/dpl_m6_hudev_hle.c ${XR}/dpl/decomp/dpl_m6_hudevc_hle.c ${XR}/dpl/dpl_m6_port.c   # r309 (M6): the ground queries one stage ahead
    ${XR}/dpl/decomp/dpl_m6_partcull.c   # M6 (11-15) B7: PER-PART CAR CULL, called from the view row 0x252250 (dpl_lod_view_hle.c; switch dpl_m6_part_cull, default 0)
    ${XR}/dpl/decomp/dpl_m7_ai.c ${XR}/dpl/dpl_m7.c   # (M7-6 12-17: the copies ${DPL_M7AI_SRCS} moved to dpl_m7ai, defined above) r311 (M7 option 2 v2): the traffic AI one tick late on its own core (AI ONE TICK LATE)
    ${XR}/dpl/decomp/dpl_nofarcity_hle.c   # r396 (material): NO DISTANT CITY
    ${XR}/dpl/decomp/dpl_tick60_hle.c ${XR}/dpl/decomp/dpl_lod_tick60rows_hle.c ${XR}/dpl/decomp/dpl_lod_tick60rows2_hle.c ${XR}/dpl/decomp/dpl_lod_tick60rows3_hle.c   # r402 (recchain): 60 HZ GAME TICKS and its 6 rows; revision b: + 3 rows (dpl_lod_tick60rows2_hle.c: 0x1343D0, 0x19C9C0, 0x1C9DD0); revision c: + 1 row (dpl_lod_tick60rows3_hle.c: 0x1BC700)
    ${XR}/dpl/decomp/dpl_recchain_tick60i_hle.c ${XR}/dpl/decomp/dpl_recchain_road_hle.c   # recchain (11-11): 60 HZ GAME TICKS revision i, the cop chase driver's 3 rows (0x5C7A0, 0x5DCF0, 0x556B0)
    ${XR}/dpl/decomp/dpl_recchain_tick60j_hle.c   # recchain (11-12): 60 HZ GAME TICKS revision j, the traffic lights' row (0x23F450); the triggers' edit is in dpl_lod_e9*_hle.c
    ${XR}/dpl/decomp/dpl_recchain_tick60l_hle.c ${XR}/dpl/decomp/dpl_recchain_police_hle.c ${XR}/dpl/decomp/dpl_recchain_fx60_hle.c   # recchain (11-13): 60 HZ GAME TICKS revision l, CHASE AIM AT FULL RATE: the chase AI's history row (0x5EFA0)
    ${XR}/dpl/decomp/dpl_prophit_hle.c   # r399 (material): the row of 0x199040, VANISH WHEN HIT
    ${XR}/dpl/decomp/dpl_props0_hle.c   # r395 (material): PROPS 0 %
    ${XR}/dpl/decomp/dpl_props_piece_hle.c   # material (11-11): PIECES TEST FIRST, the row of 0x19E500 (a timed copy, entry gate)
    ${XR}/dpl/decomp/dpl_props_piecegate.c   # material (11-11): its gate, switch dpl_piece_first (dpl_props_piece.h beside it)
    ${XR}/dpl/decomp/dpl_narrow_hle.c ${XR}/dpl/decomp/dpl_boxreject_hle.c   # P2 (11-12): A11, the typed pair unit (the row DplNp1E320) and BOX REJECT (switch dpl_boxreject; dpl_boxreject.h beside it)
    ${XR}/dpl/decomp/dpl_physics_sweep_hle.c ${XR}/dpl/decomp/dpl_physics_sweepc_hle.c ${XR}/dpl/decomp/dpl_physics_sweepv_hle.c   # P2 (11-15) L1: WHEEL RAYS TYPED, the row DplSweep18AF0 on 0x18AF0 (switch dpl_sweep_typed: 1 typed body, 0 its verbatim copy)
    ${XR}/dpl/decomp/dpl_fixeddt_hle.c   # recchain (11-15) E5: FIXED DT (REPLAY), the row DplQpc on 0x23F99F (switch dpl_fixdt_hz, default 0 = the lift's rdtsc)
    ${XR}/dpl/decomp/dpl_material_ovl_hle.c   # r391 (material): the row of 0x241E4B, ASYNC ARCHIVE READS' completion point
    ${XR}/dpl/decomp/dpl_f4_hle.c   # r313 (M4 F4a): the sky as a typed job beside the occlusion manager (SKY JOB)
    ${DPL_T2W_SRCS} ${XR}/dpl/dpl_tick2w_port.c   # r331 (recchain tick2w v3): LIGHT SLOTS ON A WORKER / PHYSICS ONE TICK LATE
    ${XR}/dpl/decomp/dpl_physics_get.c ${XR}/dpl/decomp/dpl_physics_doless.c ${XR}/dpl/decomp/dpl_recchain_animlod_hle.c ${XR}/dpl/decomp/dpl_cuttracks_hle.c ${XR}/dpl/decomp/dpl_imgfindsplit_hle.c ${XR}/dpl/decomp/dpl_material_skel_hle.c ${XR}/dpl/decomp/dpl_skelsplit_hle.c ${XR}/dpl/decomp/dpl_lod_skyenv_hle.c ${XR}/dpl/decomp/dpl_lod_skyenvc_hle.c ${XR}/dpl/decomp/dpl_lod_camlos_hle.c ${XR}/dpl/decomp/dpl_lod_camlosm_hle.c ${XR}/dpl/decomp/dpl_lod_camlosc_hle.c ${XR}/dpl/decomp/dpl_lod_pedfar_hle.c ${XR}/dpl/decomp/dpl_lod_pedfar.c ${XR}/dpl/decomp/dpl_lod_pedfarc_hle.c ${XR}/dpl/decomp/dpl_material_player_hle.c ${XR}/dpl/decomp/dpl_material_playerc_hle.c ${XR}/dpl/decomp/dpl_bd780split_hle.c ${XR}/dpl/decomp/dpl_bd780_hle.c ${XR}/dpl/decomp/dpl_lod_camupd_hle.c ${XR}/dpl/decomp/dpl_lod_camupdc_hle.c ${XR}/dpl/decomp/dpl_lod_e9_hle.c ${XR}/dpl/decomp/dpl_lod_e9c_hle.c ${XR}/dpl/decomp/dpl_lod_d2f00_hle.c ${XR}/dpl/decomp/dpl_lod_d2f00c_hle.c ${XR}/dpl/decomp/dpl_material_litterd.c ${XR}/dpl/decomp/dpl_lod_bd210_hle.c ${XR}/dpl/decomp/dpl_lod_bd210c_hle.c ${XR}/dpl/decomp/dpl_material_debris_hle.c ${XR}/dpl/decomp/dpl_material_debrisd.c ${XR}/dpl/decomp/dpl_lod_m4fxt_hle.c ${XR}/dpl/decomp/dpl_lod_m4fxtc_hle.c ${XR}/dpl/decomp/dpl_pedfill.c ${XR}/dpl/decomp/dpl_pedfill_copy_hle.c ${XR}/dpl/decomp/dpl_rec_quadv_hle.c ${XR}/dpl/decomp/dpl_rec_partnat_hle.c ${XR}/dpl/decomp/dpl_rec_quadvc_hle.c ${XR}/dpl/decomp/dpl_material_ray_hle.c ${XR}/dpl/decomp/dpl_material_raywalk_hle.c ${XR}/dpl/decomp/dpl_material_rayc_hle.c ${XR}/dpl/decomp/dpl_rec_hudq_hle.c ${XR}/dpl/decomp/dpl_rec_hudqc_hle.c ${XR}/dpl/decomp/dpl_lod_g22_hle.c ${XR}/dpl/decomp/dpl_lod_g22c_hle.c ${XR}/dpl/decomp/dpl_phys95000_hle.c ${XR}/dpl/decomp/dpl_rec_occinst_hle.c ${XR}/dpl/decomp/dpl_rec_occinstc_hle.c ${XR}/dpl/decomp/dpl_lod_carv_hle.c ${XR}/dpl/decomp/dpl_lod_carvc_hle.c   # r369 CAR VISUAL TYPED (0x21ADA0); r367 OCC INSTANCES TYPED (0x1E3B60); r364 TICK SLOT 22 TYPED; r363 HUD QUADS TYPED (0x251A80); r362 PEDFILL + QUAD VERTS + RAY TYPED + FX v2; r361 FX TYPED (0x11DAB0) + M7 v3.5; r360 WORLD BD210 TYPED + DEBRIS DENSITY; r359 VTABLE E9EB0 TYPED + LITTER DENSITY; r358 CAMERA UPDATE TYPED v2 (0x1C7780 row + copy); r351 WORLD UPDATE TIMER (0xBD780 timed copy); r348 PLAYER TYPED (0xF4090 rows + copies); r347 D7 FAR PEDS THINK LESS (0x14C200 row + do-less tree + copy); r346 CAMERA TYPED (0x1BFDF0 / 0x1BDAE0 rows + copies); r345 SKY TYPED (0xB75A0 tree rows + copies); r335 SKELETON LOD v2 (row + its copy of 0xF4090); r331 batch 3: physics_dv2 getters, D1 + L2 do-less, D4 anim LOD, cut tracks (0x1D7600) + its timed copy
    ${XR}/dpl/decomp/dpl_d3dx87_hle.c ${XR}/dpl/decomp/dpl_matprod_hle.c ${XR}/dpl/decomp/dpl_lookup_hle.c   # (dpl_d3dx_hle.c retired: dead-stack exact here)
    ${XR}/dpl/decomp/dpl_clip_hle.c   # section 22: the typed polygon clip (its n > 20 fallback is in dpl_loc_hle.c)
    ${XR}/dpl/decomp/dpl_view_hle.c   # section 23: the typed view from a camera 0x188FB0
    ${XR}/dpl/decomp/dpl_portal_hle.c   # section 24: the typed portal rectangle 0x189330 (calls the typed clip directly)
    ${XR}/dpl/decomp/dpl_ssa_hle.c   # section 25: record building 0x25D020, generated by the decomp's ssa.py
    ${XR}/dpl/decomp/dpl_vehpart_hle.c   # section 32: typed vehicle part draw 0x18A1C0 + lighting / matrix subtree
    ${XR}/dpl/decomp/dpl_vehwalk_hle.c ${XR}/dpl/decomp/dpl_vehnat_hle.c ${XR}/dpl/decomp/dpl_vehsw_hle.c   # section 33: typed part-tree walk (DplVehWalk for the parallel form) + leaves
    ${XR}/dpl/decomp/dpl_crt_hle.c   # section 35: the CRT floor 0x26CA27 and _ftol2 0x26CAFC, exact x87
    ${XR}/dpl/decomp/dpl_lightfix_hle.c ${XR}/dpl/decomp/dpl_lightfill_gen.c   # section 37: 0x25BCF0 + the uninitialised-light fix
    ${XR}/dpl/decomp/dpl_material_hle.c ${XR}/dpl/decomp/dpl_recchain_hle.c ${XR}/dpl/decomp/dpl_material_param_hle.c   # material P3 (B) light/fog setters + siblings; recchain P4 hand-off 2
    ${XR}/dpl/decomp/dpl_physics_memo.c   # r202: physics batch 8 - the node-point memo (dpl_phys_memo, menu PHYSICS MEMO)
    ${XR}/dpl/decomp/dpl_physics_hle.c ${XR}/dpl/decomp/dpl_physics_p236750.c   # physics P2 batches 1 and 3: agent path curve math, the 0x44930 / 0x427F0 leaves, road-curve helpers
    ${XR}/dpl/decomp/dpl_physics_path.c   # physics P2 batch 2: 0x2330E0 / 0x232F10 / 0x232B30
    ${XR}/dpl/decomp/dpl_physics_misc.c   # physics P2 batch 4: 0x42720 / 0x409E0 / 0x2160C0 / 0x235A10
    ${XR}/dpl/decomp/dpl_physics_b6.c   # physics P2 batch 6: 0x235FE0 / 0x236270 / 0x235800 / 0x1FA0A0 / 0x20FEF0
    ${XR}/dpl/decomp/dpl_physics_b7.c ${XR}/dpl/decomp/dpl_physics_ws28_hle.c   # r192: physics P2 batch 7 - the agent tick 0x44930's lifted closure typed (93 own functions)
    ${XR}/dpl/decomp/dpl_material_shadow_hle.c   # shadow flag getters 0x95780 / 0x957A0 (the menu's shadow modes)
    ${XR}/dpl/decomp/dpl_physics_tick.c ${XR}/dpl/decomp/dpl_physics_tick_names.c   # physics batch 5: the agent update 0x44930 (with its t44930 site timers), 0x235C60, 0x3FC10
    ${XR}/dpl/decomp/dpl_material_cross_hle.c   # vec3 cross 0x553D0 (106 sites)
    ${XR}/dpl/decomp/dpl_lod_view_hle.c ${XR}/dpl/decomp/dpl_lod_bbsearch_hle.c ${XR}/dpl/decomp/dpl_lod_water_hle.c ${XR}/dpl/decomp/dpl_lod_mesh_hle.c ${XR}/dpl/decomp/dpl_sincos_hle.c   # the render view's record submission (vtable 0x2F8E10 +0x44..+0x54; 0x25EAD0 / 0x25E770 inside)
    ${XR}/dpl/decomp/dpl_material_impulse_hle.c ${XR}/dpl/decomp/dpl_lod_sort_hle.c ${XR}/dpl/decomp/dpl_lod_sortn_hle.c ${XR}/dpl/decomp/dpl_lod_occ_hle.c   # r161: rigid-body impulse 0x15890, the draw-list sort 0x256345, the occluder projection 0x1E1970
    ${XR}/dpl/decomp/dpl_material_texbind_hle.c   # r163: texture bind 0x269CB0, effect pass begin 0x2699E0, technique select 0x269057 (vtable rows)
    ${XR}/dpl/decomp/dpl_material_blocks_hle.c    # r167: shader parameter blocks 0x269024 / 0x268FA5 (vtable rows)
    ${XR}/dpl/decomp/dpl_offload_hle.c ${XR}/dpl/decomp/dpl_lod_offload_hle.c ${XR}/dpl/decomp/dpl_offload_split_hle.c   # r171: the draw-pass offload (frame driver split, region, prepare / publish, view rows)
    # r157 view-bug switch (decomp section 44): the six files above are their viewbug/ forms (suspects renamed _typed) and these
    # hold the wrappers - rtrig rowoff=<hex> runs each set bit's suspect as its verbatim lift copy (0 = every row as built)
    ${XR}/dpl/decomp/dpl_particles_hle.c ${XR}/dpl/decomp/dpl_particles_gen.c   # particle submission 0x131290 (dpl_particles_off; the menu)
    ${XR}/dpl/decomp/dpl_material_query_hle.c ${XR}/dpl/decomp/dpl_material_ground_hle.c ${XR}/dpl/decomp/dpl_material_queryinto_hle.c   # the world query 0x18BDE0 (+ its per-worker form)
    ${XR}/dpl/decomp/dpl_physics_density.c ${XR}/dpl/decomp/dpl_physics_density_gen.c   # traffic / pedestrian density scale (row 0xBCFD0; the menu)
    ${XR}/dpl/decomp/dpl_material_step_hle.c   # the partner step 0x202300 under the entity update (material P3)
    # the batch cull's parallel parts (section 18: worker builds of the transform, D3DX and lookup; dpl_par.c's pool)
    ${XR}/dpl/decomp/dpl_cull_par_w.c ${XR}/dpl/decomp/dpl_cull_par_wx.c ${XR}/dpl/decomp/dpl_cull_par_wd.c ${XR}/dpl/decomp/dpl_cull_par_wl.c
    # timed copies of the lift (decomp/tools/timed_copy.py; built like the generated code, which they copy)
    ${XR}/dpl/decomp/dpl_ticksplit_hle.c ${XR}/dpl/decomp/dpl_rendersplit_hle.c
    ${XR}/dpl/decomp/dpl_fast_shadows_hle.c   # R456 (11-23): FAST SHADOWS' switch + quad call (the rendersplit gate)
    ${XR}/dpl/decomp/dpl_physics_veh_names.c ${XR}/dpl/decomp/dpl_vehsplit_hle.c   # r203: + the vehicle probes' site tables; section 21: vehicle update (the record building copy retired in r152: 0x269EE0 is a row)
    ${XR}/dpl/decomp/dpl_lod_upw_hle.c   # r200: 0x255170 DplUpWrite (the staging slots' only writer) + the dirty-page bitmap
    ${XR}/dpl/decomp/dpl_entersplit_hle.c ${XR}/dpl/decomp/dpl_enterlog_split_hle.c   # r256: dev tools' enter-attempt logger (rows DplEnterLog18DA60 / 1410D0; ENTER LOG)
    ${XR}/dpl/decomp/dpl_material_native_hle.c   # r250: the params draws' native setters (dpl_params_native / dpl_params_devirt; 5 rows renamed *Native)
    ${XR}/dpl/decomp/dpl_material_world_hle.c ${XR}/dpl/decomp/dpl_material_litter_hle.c ${XR}/dpl/decomp/dpl_material_world_names.c   # r249: the game update's world objects 0x4DD40 and litter 0x1AA2D0 (rows; tmat_4dd40 / tmat_1aa2d0)
    ${XR}/dpl/decomp/dpl_recchain_anim_hle.c ${XR}/dpl/decomp/dpl_recchain_animnat_hle.c ${XR}/dpl/decomp/dpl_recchain_bonech_hle.c ${XR}/dpl/decomp/dpl_recchain_bonerest_hle.c ${XR}/dpl/decomp/dpl_recchain_pose_hle.c ${XR}/dpl/decomp/dpl_recchain_shadowvol_hle.c ${XR}/dpl/decomp/dpl_recchain_clip_hle.c ${XR}/dpl/decomp/dpl_recchain_hot_hle.c ${XR}/dpl/decomp/dpl_recchain_emit_hle.c ${XR}/dpl/decomp/dpl_material_box_hle.c ${XR}/dpl/decomp/dpl_material_box_ssa.c ${XR}/dpl/decomp/dpl_material_input_hle.c ${XR}/dpl/decomp/dpl_recchain_snd_hle.c ${XR}/dpl/decomp/dpl_recchain_sndidle_hle.c ${XR}/dpl/decomp/dpl_recchain_sndnat_hle.c ${XR}/dpl/decomp/dpl_recchain_inwalk_hle.c ${XR}/dpl/decomp/dpl_material_f94e0_hle.c ${XR}/dpl/decomp/dpl_physics_pathseg.c ${XR}/dpl/decomp/dpl_material_texset_hle.c   # r287: + material texset 0x24A0C0 (R2); r286: + physics path segment 0x2328E0; r284: + material 0xF94E0; r282: + material input chain (6 rows) + recchain 18 (the sound frame update); r263: + recchain 16 (4 hot leaves as rows); r255: + recchain 15 (the bone chain's rest); r251: + recchain 14 (0x1E6AD0 typed); r248: recchain 12 (0x14AC60's subtree: the animation sampler, the bone chain, the cull's shadow volume)
    ${XR}/dpl/decomp/dpl_physics_hoist.c   # r246: physics batch 13 (0x234180 hoisted out of 0x447A0's agent loop, dpl_spawn_hoist; the spawner's reason counters)
    ${XR}/dpl/decomp/dpl_physics_spawn.c ${XR}/dpl/decomp/dpl_physics_spawn_names.c   # r237: physics batch 12 (the traffic spawner 0x51370 typed, DplPhys51370; the t51370 tables)
    ${XR}/dpl/decomp/dpl_physics_traffic.c ${XR}/dpl/decomp/dpl_physics_traffic_names.c ${XR}/dpl/decomp/dpl_physics_tcut.c   # r234: physics batch 11 (the traffic tick 0x53CE0 typed, DplPhys53CE0; the t53ce0 tables)
    ${XR}/dpl/decomp/dpl_physics_tprobe.c   # tick60 rev d (P2 11-09): the traffic sweep / spawner counts and the 5 s traffic probe line (read only)
    ${XR}/dpl/decomp/dpl_character_hle.c   # r234: the character changer (dev tools 3; xv_call only)
    ${XR}/dpl/decomp/dpl_emitters_hle.c ${XR}/dpl/decomp/dpl_partsubmit_hle.c ${XR}/dpl/decomp/dpl_partbuild_hle.c   # r238: tick ON fixes (the emitter clocks merged additively, the tick's particle builds replayed at the join: DplPartSubmit 0x252B00)
    ${XR}/dpl/decomp/dpl_snap_hle.c ${XR}/dpl/decomp/dpl_meshsubmit_hle.c   # r232: TICK THREAD ON (the snapshot, the tick's mesh builds replayed at the join)
    ${XR}/dpl/decomp/dpl_heap_hle.c ${XR}/dpl/decomp/dpl_heapcopy_hle.c   # r231: the game heap rows (dpl_heap_lock: the tick thread's ON mode)
    ${XR}/dpl/decomp/dpl_material_coll_hle.c ${XR}/dpl/decomp/dpl_material_search_hle.c   # r239: material's collision query 0x200ED0 typed (DplColl200ED0, called by the step v4)
    ${XR}/dpl/decomp/dpl_material_body_hle.c   # r226: material tick3 (the partner tick's body subtrees 0x15970 / 0x159E0)
    ${XR}/dpl/decomp/dpl_tickguard_hle.c   # r225: the tick guard (DplClockFire 0x1B01B0 / DplStateStep 0x1DBE80 -> dpl_tick_guard)
    ${XR}/dpl/decomp/dpl_physics_agent.c ${XR}/dpl/decomp/dpl_physics_agent_names.c   # r222: physics batch 10 (0x44760 / 0x427F0 typed; the t427f0 tables)
    ${XR}/dpl/decomp/dpl_spawn_hle.c ${XR}/dpl/decomp/dpl_warp_hle.c ${XR}/dpl/decomp/dpl_mission_hle.c   # r221: car spawner, level select / mission jump (dev tools; xv_call only)
    ${XR}/dpl/decomp/dpl_lod_wssplit.c ${XR}/dpl/decomp/dpl_material_pm_groundcb.c ${XR}/dpl/decomp/dpl_material_pm_math.c ${XR}/dpl/decomp/dpl_material_pm_ws28.c ${XR}/dpl/decomp/dpl_material_pm_ws32.c ${XR}/dpl/decomp/dpl_material_pm_ws32pm.c ${XR}/dpl/decomp/dpl_physics_ws32_hle.c   # R471 (regen 43)
    ${XR}/dpl/decomp/dpl_ticksched_hle.c   # r220: the scheduler 0x1DB630 replica (dpl_tick_mode; the batch through dpl_tick_run)
    ${XR}/dpl/decomp/dpl_camsplit_hle.c ${XR}/dpl/decomp/dpl_freecam_hle.c   # r213: the free camera (0x250230 camera setter timed copy with a read hook)
    ${XR}/dpl/decomp/dpl_era_hle.c   # r212: the era switch (Then / Now) for the menu, through xv_call (no rows, no roots)
    ${XR}/dpl/decomp/dpl_slot3split_hle.c   # r211: slot 3's traversal before the update (0xBE6A0 / 0x1C9C80 / 0x1C9D50 timed copies, car-bug post points 200..224)
    ${XR}/dpl/decomp/dpl_skysplit_hle.c ${XR}/dpl/decomp/dpl_recchain_sprite_hle.c ${XR}/dpl/decomp/dpl_recchain_cullnat_hle.c ${XR}/dpl/decomp/dpl_recchain_path_hle.c ${XR}/dpl/decomp/dpl_recchain_pathc_hle.c ${XR}/dpl/decomp/dpl_recchain_ringclr_hle.c ${XR}/dpl/decomp/dpl_recchain_fxglow_hle.c ${XR}/dpl/decomp/dpl_recchain_count60_hle.c ${XR}/dpl/decomp/dpl_recchain_wait60_hle.c ${XR}/dpl/decomp/dpl_recchain_weap60_hle.c ${XR}/dpl/decomp/dpl_recchain_chaselog.c ${XR}/dpl/decomp/dpl_vol2s_hle.c ${XR}/dpl/decomp/dpl_material_carhand_bike.c ${XR}/dpl/decomp/dpl_material_carhand_body.c ${XR}/dpl/decomp/dpl_material_carhand_coll.c ${XR}/dpl/decomp/dpl_material_carhand_cross.c ${XR}/dpl/decomp/dpl_material_carhand_entcallee.c ${XR}/dpl/decomp/dpl_material_carhand_entity.c ${XR}/dpl/decomp/dpl_material_carhand_grpsolve.c ${XR}/dpl/decomp/dpl_material_carhand_hle.c ${XR}/dpl/decomp/dpl_material_carhand_impulse.c ${XR}/dpl/decomp/dpl_material_carhand_lamps.c ${XR}/dpl/decomp/dpl_material_carhand_physics_b7.c ${XR}/dpl/decomp/dpl_material_carhand_physics_ws28.c ${XR}/dpl/decomp/dpl_material_carhand_physics_ws32.c ${XR}/dpl/decomp/dpl_material_carhand_recchain_hot.c ${XR}/dpl/decomp/dpl_material_carhand_search.c ${XR}/dpl/decomp/dpl_material_carhand_small0.c ${XR}/dpl/decomp/dpl_material_carhand_small1.c ${XR}/dpl/decomp/dpl_material_carhand_small2.c ${XR}/dpl/decomp/dpl_material_carhand_small3.c ${XR}/dpl/decomp/dpl_material_carhand_small4.c ${XR}/dpl/decomp/dpl_material_carhand_small5.c ${XR}/dpl/decomp/dpl_material_carhand_step.c ${XR}/dpl/decomp/dpl_material_carhand_tick.c ${XR}/dpl/decomp/dpl_material_carhand_vehpart.c ${XR}/dpl/decomp/dpl_sky_hle.c ${XR}/dpl/decomp/dpl_fxsplit_hle.c ${XR}/dpl/decomp/dpl_lod_fx_hle.c ${XR}/dpl/decomp/dpl_lod_fx_gen.c   # r207: + the effect lists' draw 0x11EAB0 (timed copy: TYRE / ENGINE / EXHAUST SMOKE); r199: the effect spawns 0x134A40 / 0x1349F0 (rows; CAR SMOKE)
    ${XR}/dpl/decomp/dpl_material_entity_names.c ${XR}/dpl/decomp/dpl_material_entity_hle.c ${XR}/dpl/decomp/dpl_copsleep_hle.c   # r201: + the entity / step probes' names (dpl_mat_split*); r191: the entity update 0x222B90 typed (DplEntityUpdate row; the timed copy dpl_material_split_hle.c retired)
    ${XR}/dpl/decomp/dpl_material_tick_hle.c ${XR}/dpl/decomp/dpl_material_lamps_hle.c ${XR}/dpl/decomp/dpl_material_bike_hle.c   # r172: partner tick 0x1FE6C0 (vtable row), vehicle lamps 0x214050; material 11-11: the motorbike handling 0x1F9060 (vtable row)
    ${XR}/dpl/decomp/dpl_recchain_sub151_hle.c ${XR}/dpl/decomp/dpl_recchain_sub151probe_hle.c ${XR}/dpl/decomp/dpl_recchain_bone_hle.c   # r179: recchain 4a 0x14AC60 + 4b bone pass 0x154D80 (rows); R447: + 0x14AC60's probed copy (CHARACTER UPDATE SPLIT, upd14split)
    ${XR}/dpl/decomp/dpl_loc_hle.c   # generated by the decomp's localize.py (section 20): flags as the lift
    # the renderer: Xita's D3D state drawn with vitaGL, DPL's shaders from Xita's translators
    ${DPL_RENDER_SRC} ${XR}/dpl/dpl_shaders_gen.c ${DPL_EXTRA_SRC} ${DPL_GL_SRC}
    ${XR}/dpl/dpl_vitaicons.c ${XR}/dpl/dpl_vitaicons_text.c   # port (12-24): VITA BUTTON ICONS (the game's font page and save pictures; the eight text methods by --wrap below)
    ${XR}/dpl/dpl_tick.c   # the tick thread (Phase 4): the scheduler's batches on core 2 (the coordinator's DplScheduler row)
    ${XR}/dpl/dpl_offload.c   # the draw passes on the render thread (core 2): guest context, hand-off, HLE guard
    ${XR}/dpl/dpl_cores.c   # the core layout (Halo-style: game 0, render 1, worker/tick 2, helpers 3) and each core.s and thread.s load
    ${XR}/dpl/dpl_hitch.c   # R443 (port, 11-15): HITCH LOG - a record a frame in RAM, the slow frames' [hitch] lines every 5 s (menu, default off)
    ${DPL_GXMOWN_SRC}   # R443 (port, 11-15): GXM OWNER CHECK, dpl/dpl_gxmown.c (option DPL_GXM_OWNER above)
    ${XR}/dpl/dpl_menu.c   # the port's options menu (SELECT + CIRCLE): performance knobs, port switches, the game's developer table
    ${XR}/dpl/dpl_xapi_hle.c
    # The generated default stubs, here and not in dpl_guest: every reference to them is weak, so an archive
    # member holding only them is never extracted, and ARM ld turns a call to an undefined weak function
    # into a no-op (eax keeps garbage, a stdcall's arguments stay on the stack). In this whole archive a
    # strong runtime definition still beats the weak stub.
    ${G}/xv_stubs_default.c)

# Save signatures: XAPI mixes XboxHDKey into non-roamable signatures and, when it is all zero, falls back
# to the EEPROM key (not there), signing with stack garbage - every profile then reads as damaged. Xita's
# fix: a stable non-zero virtual key (xk_crypto.c). Only that file, so the generated code keeps its flags.
set_source_files_properties(${R}/kernel/xk_crypto.c PROPERTIES COMPILE_DEFINITIONS XV_NONZERO_HD_KEY)
# the vehicle part draw's probe times (decomp section 34): a measurement build; drop for release
set_source_files_properties(${XR}/dpl/decomp/dpl_vehpart_hle.c PROPERTIES COMPILE_DEFINITIONS DPL_PROBE_TIMING)
# r180: the view-bug switch copies call 0x24EC40 through its row (DPLVB_CALL), so the r171 bridge is gone
# the decomp replacements: no fused multiply-add, so their floats stay bit-identical to the lift (never -ffast-math)
set_source_files_properties(${XR}/dpl/decomp/dpl_material_ovl_hle.c ${XR}/dpl/decomp/dpl_tick60_hle.c ${XR}/dpl/decomp/dpl_lod_tick60rows_hle.c ${XR}/dpl/decomp/dpl_lod_tick60rows2_hle.c ${XR}/dpl/decomp/dpl_lod_tick60rows3_hle.c ${XR}/dpl/decomp/dpl_recchain_tick60i_hle.c ${XR}/dpl/decomp/dpl_recchain_road_hle.c ${XR}/dpl/decomp/dpl_recchain_tick60j_hle.c ${XR}/dpl/decomp/dpl_recchain_tick60l_hle.c ${XR}/dpl/decomp/dpl_recchain_police_hle.c ${XR}/dpl/decomp/dpl_recchain_fx60_hle.c ${XR}/dpl/decomp/dpl_vehlaterows_hle.c ${XR}/dpl/decomp/dpl_prophit_hle.c ${XR}/dpl/decomp/dpl_nofarcity_hle.c ${XR}/dpl/decomp/dpl_props0_hle.c ${XR}/dpl/decomp/dpl_props_piece_hle.c ${XR}/dpl/decomp/dpl_props_piecegate.c ${XR}/dpl/decomp/dpl_obb_hle.c ${XR}/dpl/decomp/dpl_sort_hle.c ${XR}/dpl/decomp/dpl_quad_hle.c
    ${XR}/dpl/decomp/dpl_math_hle.c ${XR}/dpl/decomp/dpl_rstate_hle.c ${XR}/dpl/decomp/dpl_setup_fast_hle.c ${XR}/dpl/decomp/dpl_draw_hle.c
    ${XR}/dpl/decomp/dpl_buffer_hle.c ${XR}/dpl/decomp/dpl_xform_hle.c ${XR}/dpl/decomp/dpl_effect_hle.c
    ${XR}/dpl/decomp/dpl_alloc_hle.c ${XR}/dpl/decomp/dpl_state_hle.c ${XR}/dpl/decomp/dpl_shader_hle.c
    ${XR}/dpl/decomp/dpl_frame_hle.c ${XR}/dpl/decomp/dpl_drawconst_hle.c ${XR}/dpl/decomp/dpl_drawcall_hle.c ${XR}/dpl/decomp/dpl_material_n14_hle.c
    ${XR}/dpl/decomp/dpl_drawrun_hle.c ${XR}/dpl/decomp/dpl_member_rows_hle.c ${XR}/dpl/decomp/dpl_mainloop_hle.c ${XR}/dpl/decomp/dpl_cull_hle.c ${XR}/dpl/decomp/dpl_radd_native_hle.c ${XR}/dpl/decomp/dpl_radd_span_hle.c ${XR}/dpl/decomp/dpl_radd_hand_hle.c ${XR}/dpl/decomp/dpl_drwrap_hle.c ${XR}/dpl/decomp/dpl_drbegin_hle.c ${XR}/dpl/decomp/dpl_physics_agentpar.c ${XR}/dpl/decomp/dpl_vehloop_par_hle.c ${XR}/dpl/decomp/dpl_recchain_box_hle.c ${XR}/dpl/decomp/dpl_recchain_int_hle.c ${XR}/dpl/decomp/dpl_grpsolve_hle.c ${XR}/dpl/decomp/dpl_cntsolve_hle.c ${XR}/dpl/decomp/dpl_solver_hle.c ${XR}/dpl/decomp/dpl_matswitch_hle.c ${XR}/dpl/decomp/dpl_material_matswitch_hle.c ${XR}/dpl/decomp/dpl_m6_occ_hle.c ${XR}/dpl/decomp/dpl_boxes_hle.c ${XR}/dpl/decomp/dpl_motion_hle.c ${XR}/dpl/decomp/dpl_narrow_hle.c ${XR}/dpl/decomp/dpl_boxreject_hle.c ${XR}/dpl/decomp/dpl_partmarks.c ${XR}/dpl/decomp/dpl_material_entitypar.c ${XR}/dpl/decomp/dpl_material_entcallee_hle.c ${XR}/dpl/decomp/dpl_material_pm_crt.c ${XR}/dpl/decomp/dpl_material_pm_d3dx.c ${XR}/dpl/decomp/dpl_material_pm_entcallee.c ${XR}/dpl/decomp/dpl_material_pm_entity.c ${XR}/dpl/decomp/dpl_material_pm_guards.c ${XR}/dpl/decomp/dpl_material_pm_lamps.c ${XR}/dpl/decomp/dpl_material_pm_query.c ${XR}/dpl/decomp/dpl_material_pm_queryinto.c ${XR}/dpl/decomp/dpl_material_pm_tick.c ${XR}/dpl/decomp/dpl_material_pm_vehpart.c ${XR}/dpl/decomp/dpl_m6_ground.c ${XR}/dpl/decomp/dpl_m6_oncecull.c ${XR}/dpl/decomp/dpl_m6_rows_hle.c ${XR}/dpl/decomp/dpl_m6_pairs_hle.c ${XR}/dpl/decomp/dpl_m6_csound_hle.c ${XR}/dpl/decomp/dpl_m6_keysearch_hle.c ${XR}/dpl/decomp/dpl_m6_viewrec_hle.c ${XR}/dpl/decomp/dpl_m6_hudev_hle.c ${XR}/dpl/decomp/dpl_m6_hudevc_hle.c ${XR}/dpl/decomp/dpl_m7_ai.c ${DPL_M7AI_SRCS} ${XR}/dpl/decomp/dpl_f4_hle.c ${DPL_T2W_SRCS} ${XR}/dpl/decomp/dpl_physics_get.c ${XR}/dpl/decomp/dpl_physics_doless.c ${XR}/dpl/decomp/dpl_recchain_animlod_hle.c ${XR}/dpl/decomp/dpl_cuttracks_hle.c ${XR}/dpl/decomp/dpl_imgfindsplit_hle.c ${XR}/dpl/decomp/dpl_material_skel_hle.c ${XR}/dpl/decomp/dpl_skelsplit_hle.c ${XR}/dpl/decomp/dpl_lod_skyenv_hle.c ${XR}/dpl/decomp/dpl_lod_skyenvc_hle.c ${XR}/dpl/decomp/dpl_lod_camlos_hle.c ${XR}/dpl/decomp/dpl_lod_camlosm_hle.c ${XR}/dpl/decomp/dpl_lod_camlosc_hle.c ${XR}/dpl/decomp/dpl_lod_pedfar_hle.c ${XR}/dpl/decomp/dpl_lod_pedfar.c ${XR}/dpl/decomp/dpl_lod_pedfarc_hle.c ${XR}/dpl/decomp/dpl_material_player_hle.c ${XR}/dpl/decomp/dpl_material_playerc_hle.c ${XR}/dpl/decomp/dpl_bd780split_hle.c ${XR}/dpl/decomp/dpl_bd780_hle.c ${XR}/dpl/decomp/dpl_lod_camupd_hle.c ${XR}/dpl/decomp/dpl_lod_camupdc_hle.c ${XR}/dpl/decomp/dpl_lod_e9_hle.c ${XR}/dpl/decomp/dpl_lod_e9c_hle.c ${XR}/dpl/decomp/dpl_lod_d2f00_hle.c ${XR}/dpl/decomp/dpl_lod_d2f00c_hle.c ${XR}/dpl/decomp/dpl_material_litterd.c ${XR}/dpl/decomp/dpl_lod_bd210_hle.c ${XR}/dpl/decomp/dpl_lod_bd210c_hle.c ${XR}/dpl/decomp/dpl_material_debris_hle.c ${XR}/dpl/decomp/dpl_material_debrisd.c ${XR}/dpl/decomp/dpl_lod_m4fxt_hle.c ${XR}/dpl/decomp/dpl_lod_m4fxtc_hle.c ${XR}/dpl/decomp/dpl_pedfill.c ${XR}/dpl/decomp/dpl_pedfill_copy_hle.c ${XR}/dpl/decomp/dpl_rec_quadv_hle.c ${XR}/dpl/decomp/dpl_rec_partnat_hle.c ${XR}/dpl/decomp/dpl_rec_quadvc_hle.c ${XR}/dpl/decomp/dpl_material_ray_hle.c ${XR}/dpl/decomp/dpl_material_raywalk_hle.c ${XR}/dpl/decomp/dpl_material_rayc_hle.c ${XR}/dpl/decomp/dpl_rec_hudq_hle.c ${XR}/dpl/decomp/dpl_rec_hudqc_hle.c ${XR}/dpl/decomp/dpl_lod_g22_hle.c ${XR}/dpl/decomp/dpl_lod_g22c_hle.c ${XR}/dpl/decomp/dpl_phys95000_hle.c ${XR}/dpl/decomp/dpl_rec_occinst_hle.c ${XR}/dpl/decomp/dpl_rec_occinstc_hle.c ${XR}/dpl/decomp/dpl_lod_carv_hle.c ${XR}/dpl/decomp/dpl_lod_carvc_hle.c
    ${XR}/dpl/decomp/dpl_d3dx87_hle.c ${XR}/dpl/decomp/dpl_matprod_hle.c ${XR}/dpl/decomp/dpl_lookup_hle.c ${XR}/dpl/decomp/dpl_clip_hle.c ${XR}/dpl/decomp/dpl_view_hle.c ${XR}/dpl/decomp/dpl_portal_hle.c ${XR}/dpl/decomp/dpl_ssa_hle.c ${XR}/dpl/decomp/dpl_vehpart_hle.c ${XR}/dpl/decomp/dpl_vehwalk_hle.c ${XR}/dpl/decomp/dpl_vehnat_hle.c ${XR}/dpl/decomp/dpl_vehsw_hle.c ${XR}/dpl/decomp/dpl_crt_hle.c ${XR}/dpl/decomp/dpl_lightfix_hle.c ${XR}/dpl/decomp/dpl_lightfill_gen.c ${XR}/dpl/decomp/dpl_material_hle.c ${XR}/dpl/decomp/dpl_recchain_hle.c ${XR}/dpl/decomp/dpl_material_param_hle.c ${XR}/dpl/decomp/dpl_physics_hle.c ${XR}/dpl/decomp/dpl_physics_p236750.c ${XR}/dpl/decomp/dpl_material_step_hle.c ${XR}/dpl/decomp/dpl_physics_density.c ${XR}/dpl/decomp/dpl_physics_density_gen.c ${XR}/dpl/decomp/dpl_physics_path.c ${XR}/dpl/decomp/dpl_physics_misc.c ${XR}/dpl/decomp/dpl_physics_b6.c ${XR}/dpl/decomp/dpl_physics_b7.c ${XR}/dpl/decomp/dpl_physics_ws28_hle.c ${XR}/dpl/decomp/dpl_physics_memo.c ${XR}/dpl/decomp/dpl_material_shadow_hle.c ${XR}/dpl/decomp/dpl_physics_tick.c ${XR}/dpl/decomp/dpl_physics_tick_names.c ${XR}/dpl/decomp/dpl_material_cross_hle.c ${XR}/dpl/decomp/dpl_lod_view_hle.c ${XR}/dpl/decomp/dpl_lod_bbsearch_hle.c ${XR}/dpl/decomp/dpl_lod_water_hle.c ${XR}/dpl/decomp/dpl_lod_mesh_hle.c ${XR}/dpl/decomp/dpl_sincos_hle.c ${XR}/dpl/decomp/dpl_material_impulse_hle.c ${XR}/dpl/decomp/dpl_lod_sort_hle.c ${XR}/dpl/decomp/dpl_lod_sortn_hle.c ${XR}/dpl/decomp/dpl_lod_occ_hle.c ${XR}/dpl/decomp/dpl_material_texbind_hle.c ${XR}/dpl/decomp/dpl_material_blocks_hle.c ${XR}/dpl/decomp/dpl_offload_hle.c ${XR}/dpl/decomp/dpl_lod_offload_hle.c ${XR}/dpl/decomp/dpl_offload_split_hle.c ${XR}/dpl/decomp/dpl_material_tick_hle.c ${XR}/dpl/decomp/dpl_material_lamps_hle.c ${XR}/dpl/decomp/dpl_material_bike_hle.c ${XR}/dpl/decomp/dpl_material_entity_hle.c ${XR}/dpl/decomp/dpl_copsleep_hle.c ${XR}/dpl/decomp/dpl_entersplit_hle.c ${XR}/dpl/decomp/dpl_enterlog_split_hle.c ${XR}/dpl/decomp/dpl_material_native_hle.c ${XR}/dpl/decomp/dpl_material_world_hle.c ${XR}/dpl/decomp/dpl_material_litter_hle.c ${XR}/dpl/decomp/dpl_material_world_names.c ${XR}/dpl/decomp/dpl_recchain_anim_hle.c ${XR}/dpl/decomp/dpl_recchain_animnat_hle.c ${XR}/dpl/decomp/dpl_recchain_bonech_hle.c ${XR}/dpl/decomp/dpl_recchain_bonerest_hle.c ${XR}/dpl/decomp/dpl_recchain_pose_hle.c ${XR}/dpl/decomp/dpl_recchain_shadowvol_hle.c ${XR}/dpl/decomp/dpl_recchain_clip_hle.c ${XR}/dpl/decomp/dpl_recchain_hot_hle.c ${XR}/dpl/decomp/dpl_recchain_emit_hle.c ${XR}/dpl/decomp/dpl_material_box_hle.c ${XR}/dpl/decomp/dpl_material_box_ssa.c ${XR}/dpl/decomp/dpl_material_input_hle.c ${XR}/dpl/decomp/dpl_recchain_snd_hle.c ${XR}/dpl/decomp/dpl_recchain_sndidle_hle.c ${XR}/dpl/decomp/dpl_recchain_sndnat_hle.c ${XR}/dpl/decomp/dpl_recchain_inwalk_hle.c ${XR}/dpl/decomp/dpl_material_f94e0_hle.c ${XR}/dpl/decomp/dpl_physics_pathseg.c ${XR}/dpl/decomp/dpl_material_texset_hle.c ${XR}/dpl/decomp/dpl_physics_hoist.c ${XR}/dpl/decomp/dpl_physics_spawn.c ${XR}/dpl/decomp/dpl_physics_spawn_names.c ${XR}/dpl/decomp/dpl_physics_traffic.c ${XR}/dpl/decomp/dpl_physics_traffic_names.c ${XR}/dpl/decomp/dpl_physics_tcut.c ${XR}/dpl/decomp/dpl_character_hle.c ${XR}/dpl/decomp/dpl_emitters_hle.c ${XR}/dpl/decomp/dpl_partsubmit_hle.c ${XR}/dpl/decomp/dpl_partbuild_hle.c ${XR}/dpl/decomp/dpl_snap_hle.c ${XR}/dpl/decomp/dpl_meshsubmit_hle.c ${XR}/dpl/decomp/dpl_heap_hle.c ${XR}/dpl/decomp/dpl_heapcopy_hle.c ${XR}/dpl/decomp/dpl_material_coll_hle.c ${XR}/dpl/decomp/dpl_material_search_hle.c ${XR}/dpl/decomp/dpl_material_body_hle.c ${XR}/dpl/decomp/dpl_tickguard_hle.c ${XR}/dpl/decomp/dpl_physics_agent.c ${XR}/dpl/decomp/dpl_physics_agent_names.c ${XR}/dpl/decomp/dpl_spawn_hle.c ${XR}/dpl/decomp/dpl_warp_hle.c ${XR}/dpl/decomp/dpl_mission_hle.c ${XR}/dpl/decomp/dpl_ticksched_hle.c ${XR}/dpl/decomp/dpl_camsplit_hle.c ${XR}/dpl/decomp/dpl_freecam_hle.c ${XR}/dpl/decomp/dpl_era_hle.c ${XR}/dpl/decomp/dpl_slot3split_hle.c ${XR}/dpl/decomp/dpl_skysplit_hle.c ${XR}/dpl/decomp/dpl_recchain_sprite_hle.c ${XR}/dpl/decomp/dpl_recchain_cullnat_hle.c ${XR}/dpl/decomp/dpl_recchain_path_hle.c ${XR}/dpl/decomp/dpl_recchain_pathc_hle.c ${XR}/dpl/decomp/dpl_recchain_ringclr_hle.c ${XR}/dpl/decomp/dpl_recchain_fxglow_hle.c ${XR}/dpl/decomp/dpl_material_carhand_bike.c ${XR}/dpl/decomp/dpl_material_carhand_body.c ${XR}/dpl/decomp/dpl_material_carhand_coll.c ${XR}/dpl/decomp/dpl_material_carhand_cross.c ${XR}/dpl/decomp/dpl_material_carhand_entcallee.c ${XR}/dpl/decomp/dpl_material_carhand_entity.c ${XR}/dpl/decomp/dpl_material_carhand_grpsolve.c ${XR}/dpl/decomp/dpl_material_carhand_hle.c ${XR}/dpl/decomp/dpl_material_carhand_impulse.c ${XR}/dpl/decomp/dpl_material_carhand_lamps.c ${XR}/dpl/decomp/dpl_material_carhand_physics_b7.c ${XR}/dpl/decomp/dpl_material_carhand_physics_ws28.c ${XR}/dpl/decomp/dpl_material_carhand_physics_ws32.c ${XR}/dpl/decomp/dpl_material_carhand_recchain_hot.c ${XR}/dpl/decomp/dpl_material_carhand_search.c ${XR}/dpl/decomp/dpl_material_carhand_small0.c ${XR}/dpl/decomp/dpl_material_carhand_small1.c ${XR}/dpl/decomp/dpl_material_carhand_small2.c ${XR}/dpl/decomp/dpl_material_carhand_small3.c ${XR}/dpl/decomp/dpl_material_carhand_small4.c ${XR}/dpl/decomp/dpl_material_carhand_small5.c ${XR}/dpl/decomp/dpl_material_carhand_step.c ${XR}/dpl/decomp/dpl_material_carhand_tick.c ${XR}/dpl/decomp/dpl_material_carhand_vehpart.c ${XR}/dpl/decomp/dpl_sky_hle.c ${XR}/dpl/decomp/dpl_fxsplit_hle.c ${XR}/dpl/decomp/dpl_lod_fx_hle.c ${XR}/dpl/decomp/dpl_lod_fx_gen.c ${XR}/dpl/decomp/dpl_lod_upw_hle.c ${XR}/dpl/decomp/dpl_recchain_sub151_hle.c ${XR}/dpl/decomp/dpl_recchain_sub151probe_hle.c ${XR}/dpl/decomp/dpl_recchain_bone_hle.c ${XR}/dpl/decomp/dpl_particles_hle.c ${XR}/dpl/decomp/dpl_particles_gen.c ${XR}/dpl/decomp/dpl_material_query_hle.c ${XR}/dpl/decomp/dpl_material_ground_hle.c ${XR}/dpl/decomp/dpl_material_queryinto_hle.c
    ${XR}/dpl/decomp/dpl_cull_par_w.c ${XR}/dpl/decomp/dpl_cull_par_wx.c ${XR}/dpl/decomp/dpl_cull_par_wd.c ${XR}/dpl/decomp/dpl_cull_par_wl.c
    ${XR}/dpl/decomp/dpl_physics_sweep_hle.c ${XR}/dpl/decomp/dpl_physics_sweepc_hle.c ${XR}/dpl/decomp/dpl_physics_sweepv_hle.c ${XR}/dpl/decomp/dpl_fixeddt_hle.c ${XR}/dpl/decomp/dpl_m6_partcull.c
    ${XR}/dpl/decomp/dpl_lod_wssplit.c ${XR}/dpl/decomp/dpl_material_pm_groundcb.c ${XR}/dpl/decomp/dpl_material_pm_math.c ${XR}/dpl/decomp/dpl_material_pm_ws28.c ${XR}/dpl/decomp/dpl_material_pm_ws32.c ${XR}/dpl/decomp/dpl_material_pm_ws32pm.c ${XR}/dpl/decomp/dpl_physics_ws32_hle.c ${XR}/dpl/dpl_vitaicons_text.c PROPERTIES COMPILE_OPTIONS -ffp-contract=off)
# r413 (Material, region-cuts-r413.md): the region's params files at -Os for a footprint A/B (R413 off, R413s on). APPEND, after
# the -ffp-contract=off block above, which SETS these files' COMPILE_OPTIONS; everything else stays -O2.
option(DPL_REGION_OS "the region params files (drawcall, drawconst, material native / param, effect) at -Os" OFF)
if(DPL_REGION_OS)
    set_property(SOURCE ${XR}/dpl/decomp/dpl_drawcall_hle.c ${XR}/dpl/decomp/dpl_drawconst_hle.c ${XR}/dpl/decomp/dpl_material_native_hle.c
        ${XR}/dpl/decomp/dpl_material_param_hle.c ${XR}/dpl/decomp/dpl_effect_hle.c APPEND PROPERTY COMPILE_OPTIONS -Os)
endif()
# r338: the job runtimes' 4096-byte memcpy / memcmp to dpl_page_copy / dpl_page_cmp (dpl/dpl_fastcopy.h; FAST PAGE COPIES)
set_property(SOURCE ${XR}/dpl/decomp/dpl_pj.c ${XR}/dpl/decomp/dpl_g.c ${XR}/dpl/decomp/dpl_m7_ai.c ${XR}/dpl/decomp/dpl_snap_hle.c
    APPEND PROPERTY COMPILE_OPTIONS "-include;${XR}/dpl/dpl_fastcopy.h")
# R449 ROW MARKS OUT (port, 11-17; research/xv_cur_fn_1117 V_plan.txt 4a F3): the decomp rows' profile marks (save / set /
# restore of xv_cur_fn around every row call) compile to nothing (xita/recomp/xv_mark.h): XV_MARK_ROWS_OFF=1 on the row
# sources only - dpl/decomp/*.c and the generated dpl/m7ai, dpl/g, dpl/pj copies. dpl_guest (the lifted code: core 0's
# XV_HLE_CALL marks), the runtime, the kernel and the port's files get nothing. APPEND, and AFTER every
# set_source_files_properties(... COMPILE_DEFINITIONS ...) above (xk_crypto.c, dpl_vehpart_hle.c's DPL_PROBE_TIMING):
# those SET the property and would drop the define. xv_funchist.c gets XV_MARK_ROWS_OFF_BUILD=1 for its boot line
# ("[marks] rows off (release); parts/tick own lines"). -DDPL_MARK_KEEP=ON (e.g. a release XV_PROF=1 sampler build that
# wants the rows' nested marks): XV_MARK_KEEP=1 too, and the rows mark the shared global as before R449. The profiling
# build (DPL_PROF_THREADS) is unaffected: xv_mark.h stands down there. Check after linking: 0 xv_cur_fn relocations in
# the row functions (readelf -r against nm -S ranges).
option(DPL_MARK_KEEP "keep the decomp rows' profile marks on the shared xv_cur_fn (a sampler build)" OFF)
file(GLOB DPL_ROW_DECOMP_SRCS CONFIGURE_DEPENDS "${XR}/dpl/decomp/*.c")
set(DPL_MARK_ROW_SRCS ${DPL_ROW_DECOMP_SRCS} ${DPL_M7AI_SRCS} ${DPL_T2G_SRCS} ${DPL_T2PJ_SRCS})
set_property(SOURCE ${DPL_MARK_ROW_SRCS} APPEND PROPERTY COMPILE_DEFINITIONS XV_MARK_ROWS_OFF=1)
set_property(SOURCE ${R}/xv_funchist.c APPEND PROPERTY COMPILE_DEFINITIONS XV_MARK_ROWS_OFF_BUILD=1)
if(DPL_MARK_KEEP)
    set_property(SOURCE ${DPL_MARK_ROW_SRCS} ${R}/xv_funchist.c APPEND PROPERTY COMPILE_DEFINITIONS XV_MARK_KEEP=1)
endif()
# r290: line tables (-g) for the renderer, the GPU layer, the D3D HLE and the offload, so the VM profiler's pcs map to
# source lines (addr2line -f -i on the ELF); -g changes no code, and the eboot carries no debug sections
set_source_files_properties(${XR}/dpl/dpl_render_vgl.c ${XR}/dpl/dpl_offload.c ${XR}/dpl/gxm/xgl_core.c ${XR}/dpl/gxm/xgl_tex.c
    ${XR}/dpl/gxm/xgl_prog.c ${XR}/dpl/gxm/xgl_draw.c ${R}/kernel/xd3d.c PROPERTIES COMPILE_OPTIONS "-g")
# R450 (N14 MATRICES ON RENDER THREAD): the token evaluator (xd3d_dpl.inc xd3d_n14_core, called by the render thread's exec_draw) and
# the renderer without fused multiply-add, as the decomp's product (dpl_mm44.h). APPEND, after the SET just above (a file in the
# -ffp-contract=off block would lose it there: the last SET wins). Changes no code on the A9 (VFPv3 has no fused ops).
# R450 fix (review L4): the renderer actually built, ${DPL_RENDER_SRC} (a GPU-session build's staged copy too), not the name.
set_property(SOURCE ${DPL_RENDER_SRC} ${R}/kernel/xd3d.c APPEND PROPERTY COMPILE_OPTIONS -ffp-contract=off)
add_executable(dplr_vita
    "${CMAKE_CURRENT_SOURCE_DIR}/dpl_main.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/dpl_xbe.c"   # R479: the program from the player's own default.xbe; the VPK holds no game file
    "${CMAKE_CURRENT_SOURCE_DIR}/dpl_log.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/dpl_settings.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/dpl_first.c" "${CMAKE_CURRENT_SOURCE_DIR}/dpl_first_data.c"   # port (12-26): a first start on a new Vita
    "${CMAKE_CURRENT_SOURCE_DIR}/xk_os_vita_dpl.c")
# The system objects first and whole: the HLE definitions must beat the generated weak stubs.
target_link_libraries(dplr_vita
    -Wl,--whole-archive xita_sys -Wl,--no-whole-archive
    dpl_guest
    dpl_span
    "${FFMPEG}/lib/libavformat.a" "${FFMPEG}/lib/libavcodec.a" "${FFMPEG}/lib/libavutil.a"
    -Wl,--whole-archive dpl_m7ai -Wl,--no-whole-archive   # M7-6 (12-17): the AI copies after the game code (above)
    -Wl,--whole-archive dpl_nearjob -Wl,--no-whole-archive   # M4 (12-24, ADD96 BA416): the near cars' driver and copies
    vitashark SceShaccCgExt taihen_stub SceShaccCg_stub   # R442: vitaShaRK = the runtime shader compiler (not vitaGL); mathneon dropped (0 symbols used)
    stdc++ m pthread
    SceGxm_stub SceDisplay_stub SceAppUtil_stub SceCommonDialog_stub SceKernelDmacMgr_stub
    SceCtrl_stub SceTouch_stub SceAudio_stub ScePower_stub SceRtc_stub SceSysmodule_stub
    SceAppMgr_stub SceLibKernel_stub SceIofilemgr_stub SceKernelThreadMgr_stub
    kubridge_stub_weak   # r374: weak, so the game boots without kubridge.skprx
    ScePerf_stub_weak)   # r379: weak, resolved only when dpl_pmu.c loads libperf.suprx
# __sce_headroom: room after the text segment for the SCE module metadata (vita-elf-create puts it at the end of
# text). The default script starts the data segment at the next 64 KB boundary, and when text ended within a few KB
# of one (r95, batch 6: 3.5 KB) vita-elf-create failed and then freed an uninitialised pointer (0xC0000374).
# R443 (port, 11-15): THREAD DETAIL - every sceKernelCreateThread of every input (the port, xita_sys, dpl_guest, libpthread's
# vita_osal.o for FFmpeg / stdc++) goes through dpl/dpl_cores.c __wrap_sceKernelCreateThread, which records the thread;
# __real_sceKernelCreateThread is the SceLibKernel_stub import. dpl_cores.c calls __real_ itself, so it needs this flag.
target_link_options(dplr_vita PRIVATE -Wl,--no-enum-size-warning -Wl,-q -Wl,--defsym,__sce_headroom=0x10000
    -Wl,--wrap=sceKernelCreateThread
    -Wl,--wrap=f_000661C0 -Wl,--wrap=f_0011D2C0 -Wl,--wrap=f_00120480 -Wl,--wrap=f_001DA120 -Wl,--wrap=f_001DA1C0 -Wl,--wrap=f_001DA250 -Wl,--wrap=f_001DAB10 -Wl,--wrap=f_001DABB0 -Wl,--wrap=f_001DAEB0 -Wl,--wrap=f_001DAF60 -Wl,--wrap=f_001DB000 -Wl,--wrap=f_000E8D40 -Wl,--wrap=f_000D54D0 -Wl,--wrap=f_000DECB0 -Wl,--wrap=f_000DFA30 -Wl,--wrap=f_000E3B30 -Wl,--wrap=f_00186CD0 -Wl,--wrap=f_00186DC0 -Wl,--wrap=f_00186D30)   # R477 (12-22, ADD96 BA353 3): Recchain's path search and ring clear stand in for these two lifts (__wrap_ in dpl_recchain_path_hle.c / _ringclr_hle.c)
# M4 (12-24, ADD96 BA416): the near-car slot and the three effects submits held between its fork and its join (__wrap_ in dpl/nearjob/dpl_nearjob_hle.c)
target_link_options(dplr_vita PRIVATE -Wl,--wrap=xv_hle_DplT0022AF40Timed -Wl,--wrap=f_00118DA0 -Wl,--wrap=f_00119270 -Wl,--wrap=f_0011AD40)
# C3 HOT-CODE LAYOUT (option DPL_C3_LAYOUT above): the section order is copied next to the build (the link runs in the build
# folder, so its relative name needs no quoting of the tree's spaces); a changed order file relinks (LINK_DEPENDS).
if(DPL_C3_LAYOUT)
    configure_file("${DPL_C3_ORDER}" "${CMAKE_CURRENT_BINARY_DIR}/c3_order.txt" COPYONLY)
    target_link_options(dplr_vita PRIVATE -Wl,--section-ordering-file=c3_order.txt)
    set_property(TARGET dplr_vita APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/c3_order.txt")
endif()
# R443 (port, 11-15): GXM OWNER CHECK's wraps: sceGxmCreateContext (it names the render thread) and the entries of GXO_ENTRIES
# in dpl/dpl_gxmown.c - the same names there and here: a --wrap here without its __wrap_ there is an undefined __wrap_ at the
# link, a __wrap_ there without its --wrap here an undefined __real_. They catch every caller's calls.
if(DPL_GXM_OWNER)
    target_link_options(dplr_vita PRIVATE
        -Wl,--wrap=sceGxmCreateContext -Wl,--wrap=sceGxmBeginScene -Wl,--wrap=sceGxmEndScene -Wl,--wrap=sceGxmFinish
        -Wl,--wrap=sceGxmDraw -Wl,--wrap=sceGxmSetVertexProgram -Wl,--wrap=sceGxmSetFragmentProgram
        -Wl,--wrap=sceGxmReserveVertexDefaultUniformBuffer -Wl,--wrap=sceGxmReserveFragmentDefaultUniformBuffer
        -Wl,--wrap=sceGxmSetVertexStream -Wl,--wrap=sceGxmSetFragmentTexture -Wl,--wrap=sceGxmSetFrontDepthFunc
        -Wl,--wrap=sceGxmSetBackDepthFunc -Wl,--wrap=sceGxmSetFrontDepthWriteEnable -Wl,--wrap=sceGxmSetBackDepthWriteEnable
        -Wl,--wrap=sceGxmSetFrontDepthBias -Wl,--wrap=sceGxmSetBackDepthBias -Wl,--wrap=sceGxmSetFrontStencilFunc
        -Wl,--wrap=sceGxmSetBackStencilFunc -Wl,--wrap=sceGxmSetFrontStencilRef -Wl,--wrap=sceGxmSetBackStencilRef
        -Wl,--wrap=sceGxmSetViewport -Wl,--wrap=sceGxmSetCullMode -Wl,--wrap=sceGxmSetFrontFragmentProgramEnable
        -Wl,--wrap=sceGxmSetBackFragmentProgramEnable -Wl,--wrap=sceGxmSetFrontPolygonMode -Wl,--wrap=sceGxmSetBackPolygonMode
        -Wl,--wrap=sceGxmSetRegionClip -Wl,--wrap=sceGxmSetTwoSidedEnable -Wl,--wrap=sceGxmSetUniformDataF
        -Wl,--wrap=sceGxmDisplayQueueAddEntry -Wl,--wrap=sceGxmShaderPatcherCreate
        -Wl,--wrap=sceGxmShaderPatcherCreateVertexProgram -Wl,--wrap=sceGxmShaderPatcherCreateFragmentProgram
        -Wl,--wrap=sceGxmShaderPatcherCreateMaskUpdateFragmentProgram -Wl,--wrap=sceGxmShaderPatcherRegisterProgram
        -Wl,--wrap=sceGxmCreateRenderTarget -Wl,--wrap=sceGxmDestroyRenderTarget
    )
endif()

vita_create_self(eboot.bin dplr_vita UNSAFE)

# param.sfo and the VPK by hand: vita.cmake's vita_create_vpk breaks on a path with spaces.
# ATTRIBUTE2=12: the extended memory budget.
set(SFO  "${CMAKE_CURRENT_BINARY_DIR}/param.sfo")
set(VPK  "${CMAKE_CURRENT_BINARY_DIR}/dplr.vpk")
set(SELF "${CMAKE_CURRENT_BINARY_DIR}/eboot.bin.out")
set(LA   "${CMAKE_CURRENT_SOURCE_DIR}/sce_sys")
add_custom_command(OUTPUT "${SFO}"
    COMMAND "${VITA_MKSFOEX}" -s "APP_VER=${VITA_VERSION}" -s "TITLE_ID=${VITA_TITLEID}" -d ATTRIBUTE2=12 "${VITA_APP_NAME}" "${SFO}"
    COMMENT "param.sfo" VERBATIM)
add_custom_command(OUTPUT "${VPK}"
    COMMAND "${VITA_PACK_VPK}" -s "${SFO}" -b "${SELF}"
            -a "${LA}/icon0.png=sce_sys/icon0.png"
            -a "${LA}/pic0.png=sce_sys/pic0.png"
            -a "${LA}/livearea/contents/bg.png=sce_sys/livearea/contents/bg.png"
            -a "${LA}/livearea/contents/startup.png=sce_sys/livearea/contents/startup.png"
            -a "${LA}/livearea/contents/button_config.png=sce_sys/livearea/contents/button_config.png"
            -a "${LA}/livearea/contents/template.xml=sce_sys/livearea/contents/template.xml"
            "${VPK}"
    DEPENDS "${SFO}" "${SELF}"
    COMMENT "dplr.vpk" VERBATIM)
add_custom_target(dplr_vpk ALL DEPENDS "${VPK}")
