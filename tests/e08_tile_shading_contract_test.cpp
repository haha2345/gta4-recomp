/*
 * tests/e08_tile_shading_contract_test.cpp
 *
 * Host contract tests for E08 VK_QCOM_tile_shading (v1) 0-apron policy guards.
 */
#include "e08_tile_shading.h"

#include <cassert>
#include <cstdio>

using namespace gta4::vk;

int main() {
    assert(!parse_e08_tile_shading_env(nullptr));
    assert(!parse_e08_tile_shading_env("0"));
    assert(parse_e08_tile_shading_env("1"));
    assert(parse_e08_tile_shading_env("on"));

    /* Strict 0-apron and FDM mutual exclusion (VUID-10643) */
    auto rp_ok = evaluate_e08_tile_shading_rp_policy(true, true, true, false);
    assert(rp_ok.enable_tile_shading_rp && rp_ok.apron_w == 0u && rp_ok.apron_h == 0u);
    auto rp_fdm = evaluate_e08_tile_shading_rp_policy(true, true, true, true);
    assert(!rp_fdm.enable_tile_shading_rp && rp_fdm.apron_w == 0u && rp_fdm.apron_h == 0u);
    auto rp_off = evaluate_e08_tile_shading_rp_policy(false, true, true, false);
    assert(!rp_off.enable_tile_shading_rp);

    /* GBR1 copy mode selection: DispatchTile only when both slots have STORAGE_BIT */
    assert(evaluate_e08_gbr1_copy_mode(true, true, true, true, true, false) == E08Gbr1CopyMode::DispatchTile);
    assert(evaluate_e08_gbr1_copy_mode(true, true, true, true, false, false) == E08Gbr1CopyMode::PerTileDraw);
    assert(evaluate_e08_gbr1_copy_mode(true, true, true, false, false, false) == E08Gbr1CopyMode::PerTileDraw);
    assert(evaluate_e08_gbr1_copy_mode(true, true, true, true, true, true) == E08Gbr1CopyMode::StandardDraw);
    assert(evaluate_e08_gbr1_copy_mode(false, true, true, true, true, false) == E08Gbr1CopyMode::StandardDraw);

    /* Fullscreen deferred lighting per-tile draw guard */
    assert(evaluate_e08_deferred_per_tile_draw(true, true, true, 5u, 2u, 1u, false, false));
    assert(!evaluate_e08_deferred_per_tile_draw(true, true, true, 5u, 128u, 1u, false, false)); /* 3D light volume */
    assert(!evaluate_e08_deferred_per_tile_draw(true, true, true, 1u, 2u, 1u, false, false));   /* G-Buffer geometry */
    assert(!evaluate_e08_deferred_per_tile_draw(true, true, true, 5u, 2u, 1u, true, false));    /* Active occ query */

    std::printf("[PASS] e08_tile_shading_contract_test: 0-apron invariant, FDM/occ-query guards, and per-tile dispatch/draw policies verified.\n");
    return 0;
}
