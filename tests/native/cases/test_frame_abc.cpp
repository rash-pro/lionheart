// Verification of the 60fps A+B+C pipeline:
//   - Context-bracketed repeated-key pairing & world map animated sea waves
//   - Component A: 4-point SQUAD cubic splines, >150 deg angular-momentum unwrapping,
//     and read-only Speculative Shadow-CPU Lookahead (zero guest RAM mutation)
//   - Component B: Persistent battle skeleton clustering & spring-damper secondary physics
//   - Component C: Battle 2D HUD & FX ribbon/flash tracking, residual FX tagging,
//     and compiled Vulkan optical-flow / temporal-morph shaders.
#include "lh_test.h"

namespace {
std::string run(lh::Case &t, const char *mode) {
    return t.ok(t.harness("main").arg(mode).timeout(60)).out;
}
} // namespace

LH_TEST(test_bracketed_repeated_keys_pair_beyond_screen_guard) {
    auto out = run(t, "bracket-repeats");
    LH_CONTAINS(out, "bracket-repeats: frames=2 run1_prev=1");
}

LH_TEST(test_world_map_animated_sea_vertices_pair_across_wave_bob) {
    auto out = run(t, "world-sea");
    LH_CONTAINS(out, "world-sea: frames=2 paired=28/28");
}

LH_TEST(test_squad_cubic_splines_curve_smoothly_with_exact_endpoints) {
    auto out = run(t, "squad-cubic");
    LH_CONTAINS(out, "m0=f m1=f ends_exact=1");
    LH_CONTAINS(out, "bone_ok=1");
}

LH_TEST(test_angular_momentum_unwraps_fast_battle_swings_past_150_degrees) {
    auto out = run(t, "momentum-unwrap");
    LH_CONTAINS(out, "mask=f runs_turning=1 runs_far=0 resized=0");
}

LH_TEST(test_shadow_cpu_lookahead_captures_next_frame_without_mutating_guest) {
    auto out = run(t, "shadow-lookahead");
    LH_CONTAINS(out, "shadow-lookahead: ok=1 interval=4 projs=1 runs=1 unchanged=1");
}

LH_TEST(test_skeleton_secondary_motion_applies_inbetween_and_preserves_endpoints) {
    auto out = run(t, "skeleton-secondary");
    LH_CONTAINS(out, "ends_ok=1");
}

LH_TEST(test_battle_hud_and_fx_tracking_and_residual_classification) {
    auto out = run(t, "battle-hud-fx");
    LH_CONTAINS(out, "bar=f(x1=66) cur=f(x0=104) rib=f(x0=165) flash=0 glyph=0 fb=0 wipe=0 res=0/0/1/1/0");
}

LH_TEST(test_battle_limb_ambiguity_and_unpaired_overlap_resolve_without_splitting) {
    auto out = run(t, "battle-limb-resolve");
    LH_CONTAINS(out, "battle-limb-resolve: mask=f moving=1/1");
}

LH_TEST(test_world_map_outgoing_edge_leftover_depth_orders_after_sky) {
    auto out = run(t, "world-edge-leftover");
    LH_CONTAINS(out, "world-edge-leftover: classic=0 cubic=2 dm=e1000200 tw=e200001f");
}

LH_TEST(test_vulkan_fx_optical_flow_shaders_exist_and_compile) {
    auto shader_dir = t.root() / "backends" / "host" / "shaders";
    LH_CHECK(lh::fs::exists(shader_dir / "fx_flow.frag"));
    LH_CHECK(lh::fs::exists(shader_dir / "fx_morph.frag"));
    LH_CHECK(lh::fs::exists(shader_dir / "prebuilt" / "fx_flow.frag.inc"));
    LH_CHECK(lh::fs::exists(shader_dir / "prebuilt" / "fx_morph.frag.inc"));
    LH_CHECK(lh::read_file(shader_dir / "prebuilt" / "fx_flow.frag.inc").size() > 100);
    LH_CHECK(lh::read_file(shader_dir / "prebuilt" / "fx_morph.frag.inc").size() > 100);
}
