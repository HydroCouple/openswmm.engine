// SPDX-License-Identifier: Apache-2.0

/**
 * @file      test_sigma_conservation.cpp
 * @brief     Tests for sigma conservation.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/solver/InertialEdges.hpp"
#include "2d/subsurface/SubsurfaceSolver.hpp"
#include "2d/subsurface/SigmaColumn.hpp"
#include "2d/subsurface/SigmaMoving.hpp"
#include "2d/data/SurfaceStateData.hpp"
#include "2d/data/SolverOptions2D.hpp"
#include <algorithm>
#include <cmath>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>
#include <random>
#include <sstream>
#include <string>
using namespace openswmm::twoD;
namespace {
constexpr auto laws = {SoilChar::GARDNER, SoilChar::RUSSO, SoilChar::BROOKS_COREY,
                       SoilChar::VAN_GENUCHTEN};
struct Rig {
    MeshData mesh;
    InertialEdges edges;
    SurfaceStateData surf;
    SolverOptions2D opts;
    SubsurfaceConfig cfg;
    SubsurfaceSolver gw;
    /**
     * @brief Initialize the single-cell sigma-column conservation fixture.
     *
     * Builds a 4 m2 triangular surface at 10 m elevation, a 2 m aquifer thickness, one node-bed
     * connection and BOUNDARY_ET, then fatally asserts successful groundwater initialization. Repeated
     * calls append node-bed configuration rather than clearing it; intended fresh fixture use. No
     * groundwater step occurs.
     *
     * @param[in] law Soil characteristic law selected in cfg.
     * @param[in] table Initial water-table height meters above aquifer base, default one.
     * @param[in] ks Hydraulic conductivity m/s, default 0.01.
     * @param[in] units Nonzero consistent authoring-to-SI factors used to inverse-convert configured
     *     parameters.
     * @param[in] capillary Enable capillary diffusion when true.
     * @param[in] layers Positive sigma-layer count accepted by initialization, default eight.
     * @param[in] et GW_ET mode, default BOUNDARY_ET.
     */
    void init(SoilChar law, double table = 1, double ks = .01, GwUnitFactors units = {},
              bool capillary = false, int layers = 8, const char* et = "BOUNDARY_ET") {
        mesh.resize_vertices(3);
        mesh.vx = {0, 4, 0};
        mesh.vy = {0, 0, 2};
        mesh.vz = {10, 10, 10};
        mesh.resize_triangles(1);
        mesh.set_triangle(0, 0, 1, 2);
        mesh.mannings_n[0] = .03;
        buildMeshTopology(mesh);
        edges.build(mesh);
        surf.resize(1, mesh.n_edge_slots());
        cfg.options.authored = true;
        cfg.options.closure = GwClosure::SIGMA;
        cfg.options.force_closed_form = true;
        cfg.options.capillary_diff = capillary;
        cfg.options.m_layers = layers;
        cfg.options.soil_char = law;
        cfg.options.gw_et = et;
        GwAquiferRow row;
        row.Ks = ks / units.rate;
        row.zs = 2 / units.length;
        row.hg0 = table / units.length;
        row.alpha = 2 / units.inv_len;
        row.psi_b = .2 / units.length;
        cfg.rows = {row};
        cfg.node_beds.push_back({0, 0, .01, .1, 1});
        std::vector<std::string> warnings;
        ASSERT_EQ(gw.initialize(mesh, edges, opts, units, 1, cfg, warnings), "");
    }
    /**
     * @brief Assign one groundwater tier and execute its cell interval.
     *
     * Requires successful fixture initialization and consistent surf storage. Calls assignTiers(dt,1)
     * then fireGwCells(0,dt,surf,time), mutating groundwater/surface state and ledgers; adds no
     * independent success check.
     *
     * @param[in] dt Positive intended interval seconds.
     * @param[in] time Interval time origin seconds, default zero.
     */
    void fire(double dt, double time = 0) {
        gw.assignTiers(dt, 1);
        gw.fireGwCells(0, dt, surf, time);
    }
    /**
     * @brief Assert sigma-column bounds and water/ET bookkeeping closure.
     *
     * Requires initialized single-cell arrays with valid layer extents. Checks volume continuity to
     * 2e-11, table bounds, residual/saturation moisture bounds, hu against reconstructed column storage
     * and PET partition including pending ET. Records nonfatal expectations without advancing or
     * mutating state; not a general multi-cell validator.
     */
    void check() const {
        const auto& s = gw.state();
        EXPECT_NEAR(s.continuityResidual(), 0, 2e-11);
        EXPECT_GE(s.hg[0], 0);
        EXPECT_LE(s.hg[0], s.zs[0]);
        for (double th : s.theta_sigma) {
            EXPECT_GE(th, s.theta_r[0] - 1e-13);
            EXPECT_LE(th, s.theta_s[0] + 1e-13);
        }
        EXPECT_NEAR(s.hu[0],
                    sigma::columnStorage(s.theta_sigma.data(), s.m_layers, 1, s.zs[0] - s.hg[0]),
                    1e-13);
        EXPECT_NEAR(s.et_potential_cumulative[0],
                    s.et_surface_cumulative[0] + s.et_soil_cumulative[0] +
                        s.et_unused_cumulative[0] + s.et_pending[0],
                    1e-13);
    }
};
}
TEST(SigmaConservation, ClosedHighConductivityCannotCreateWaterOrSaturationExcess) {
    for (auto law : laws)
        for (double table : {0., 1., 1.999999, 2.})
            for (double dt : {.1, 1., 10.}) {
                SCOPED_TRACE(std::to_string(int(law)) + "/" + std::to_string(table) + "/" +
                             std::to_string(dt));
                Rig r;
                r.init(law, table);
                const double initial = r.gw.state().storage();
                for (int k = 0; k < 10; ++k) {
                    r.fire(dt, k * dt);
                    r.check();
                }
                EXPECT_NEAR(r.gw.state().storage(), initial, 2e-11);
                EXPECT_NEAR(r.gw.state().led_dunne, 0, 2e-11);
            }
}
TEST(SigmaConservation, ClosedMovingTableAndEtSpendOnlyTheSameInitialWater) {
    for (auto law : laws)
        for (double dt : {.1, 1., 10.}) {
            Rig r;
            r.init(law);
            const double initial = r.gw.state().storage();
            for (int k = 0; k < 10; ++k) {
                r.gw.bookSurfaceEt(0, dt, 4.0476e-6, 0);
                r.fire(dt, k * dt);
                r.check();
            }
            EXPECT_GT(r.gw.state().led_et, 0);
            EXPECT_NEAR(initial - r.gw.state().storage(), r.gw.state().led_et, 2e-11);
            EXPECT_NEAR(r.gw.state().led_dunne, 0, 2e-11);
        }
}
TEST(SigmaConservation, IntakeEtAndNumericalRejectionRemainPaired) {
    for (auto law : laws)
        for (double table : {1., 1.999999, 2.}) {
            Rig r;
            r.init(law, table);
            double offered = 0;
            for (int k = 0; k < 30; ++k) {
                const double dt = k % 2 ? 1 : .25;
                const double input = k % 3 ? .0001 : .02;
                offered += input;
                r.gw.state().xacc_from_surface[0] += input;
                r.gw.bookSurfaceEt(0, dt, 1e-5, 0);
                r.fire(dt, k);
                r.check();
            }
            EXPECT_NEAR(r.gw.state().led_infil_in, offered, 1e-13);
            EXPECT_NEAR(r.gw.state().xacc_to_surface[0],
                        r.gw.state().led_reject + r.gw.state().led_dunne, 1e-13);
        }
}
TEST(SigmaConservation, SignedNodeAndLinkReceiptsShareMovingTableStorage) {
    for (auto law : laws)
        for (double node : {-.0005, .0005})
            for (double link : {-.0004, .0004})
                for (double table : {1., 1.999999, 2.}) {
                    Rig r;
                    r.init(law, table);
                    r.gw.state().c_loss[0] = .001;
                    for (int k = 0; k < 20; ++k) {
                        r.gw.state().nacc[0] = node;
                        r.gw.bookLinkSeepage(0, link);
                        r.gw.bookSurfaceEt(0, 1, 1e-5, 0);
                        r.fire(1, k);
                        r.check();
                        EXPECT_NEAR(r.gw.state().qnode_last[0], node, 1e-15);
                    }
                    EXPECT_EQ(r.gw.nodeRefunds(), 0);
                    EXPECT_NEAR(r.gw.state().led_node, node * 20, 1e-13);
                    EXPECT_NEAR(r.gw.state().led_link, link * 20, 1e-13);
                }
}
TEST(SigmaConservation, DeepLossCannotSpendWaterNeededForResidualStorage) {
    for (auto law : laws) {
        Rig r;
        r.init(law);
        r.gw.state().c_loss[0] = 1;
        bool reached_floor = false;
        for (int k = 0; k < 4; ++k) {
            const double requested = r.gw.state().hg[0] / r.gw.state().zs[0] * 10 * 4;
            const double before = r.gw.state().led_deep;
            r.fire(10, k * 10);
            r.check();
            reached_floor |= r.gw.state().hg[0] < 1e-12;
            EXPECT_GE(r.gw.state().qdeep_last[0], 0);
            EXPECT_LE(r.gw.state().led_deep - before, requested + 1e-13);
            EXPECT_GE(r.gw.state().storage(), 4 * 2 * r.gw.state().theta_r[0] - 1e-12);
        }
        EXPECT_GT(r.gw.state().led_deep, 0);
        EXPECT_TRUE(reached_floor);
    }
}
TEST(SigmaConservation, UsAndSiInputsGiveTheSamePhysicalMovingTable) {
    for (auto law : laws) {
        Rig si, us;
        si.init(law);
        GwUnitFactors units;
        units.length = .3048;
        units.inv_len = 1 / .3048;
        units.rate = .0254 / 3600;
        us.init(law, 1, .01, units);
        for (int k = 0; k < 30; ++k) {
            for (auto* r : {&si, &us}) {
                r->gw.state().xacc_from_surface[0] += .001;
                r->gw.bookSurfaceEt(0, 1, 1e-5, 0);
                r->fire(1, k);
                r->check();
            }
            EXPECT_NEAR(si.gw.state().hg[0], us.gw.state().hg[0], 1e-12);
            EXPECT_NEAR(si.gw.state().hu[0], us.gw.state().hu[0], 1e-12);
        }
    }
}

TEST(SigmaConservation, CapillarySweepAndLayerCountsRetainTheSameWaterBudget) {
    for (auto law : laws)
        for (int layers : {2, 4, 8, 32})
            for (double table : {0., 1., 1.999999, 2.}) {
                Rig r;
                r.init(law, table, .01, {}, true, layers);
                for (int k = 0; k < 20; ++k) {
                    r.gw.state().xacc_from_surface[0] += .001;
                    r.gw.bookSurfaceEt(0, .1, 1e-5, 0);
                    r.gw.bookLinkSeepage(0, .0001);
                    r.fire(.1, k * .1);
                    r.check();
                }
            }
}
TEST(SigmaConservation, SignedWellsAndPairedInertMassCloseAtMovingAndFullTables) {
    for (auto law : laws)
        for (double table : {1., 1.999999, 2.}) {
            Rig r;
            r.init(law, table);
            RowLayoutLite rows;
            rows.n_species = 1;
            rows.n_pollut = 1;
            rows.names = {"P"};
            std::vector<std::string> warnings;
            r.gw.initTransport(rows, nullptr, {}, warnings);
            auto& t = r.gw.transport();
            const auto& w = r.gw.state();
            t.sat_mass[0] = w.hg[0] * w.theta_s[0] * 4 * 3;
            t.unsat_mass[0] = w.hu[0] * 4 * 2;
            t.init_mass[0] = t.sat_mass[0] + t.unsat_mass[0];
            GwResolvedSource source;
            source.cells = {{0, 1}};
            source.flow.times = {0, 5, 10, 15, 20};
            source.flow.values = {.02, .02, -.01, -.01, .02};
            GwResolvedSourceTerm term;
            term.row = 0;
            term.signal.constant = 4;
            source.terms = {term};
            r.gw.setSources({source});
            r.gw.state().c_loss[0] = .001;
            for (int k = 0; k < 80; ++k) {
                r.gw.state().xacc_from_surface[0] += .002;
                t.xacc_from_surface[0] += .002 * 5;
                r.gw.bookSurfaceEt(0, .25, 1e-5, 0);
                r.fire(.25, k * .25);
                r.check();
                EXPECT_NEAR(t.residual(0), 0, 1e-11);
                EXPECT_GE(t.sat_mass[0], 0);
                EXPECT_GE(t.unsat_mass[0], 0);
                EXPECT_NEAR(t.xacc_to_surface[0], t.lost_dunne[0], 1e-12);
            }
            EXPECT_GT(t.gained_source[0], 0);
            EXPECT_GT(t.lost_source[0], 0);
            EXPECT_DOUBLE_EQ(t.lost_et[0], 0);
            if (table > 1.99) {
                EXPECT_GT(w.led_dunne, 0);
                EXPECT_GT(t.lost_dunne[0], 0);
            }
        }
}
TEST(SigmaConservation, LateralWaterAndMassRemainConservativeAcrossDifferentTiers) {
    for (auto law : laws)
        for (int tiers : {1, 4}) {
            SCOPED_TRACE(std::to_string(int(law)) + "/tiers=" + std::to_string(tiers));
            MeshData mesh;
            mesh.resize_vertices(4);
            mesh.vx = {0, 4, 0, 4};
            mesh.vy = {0, 0, 2, 2};
            mesh.vz = {10, 10, 10, 10};
            mesh.resize_triangles(2);
            mesh.set_triangle(0, 0, 1, 2);
            mesh.set_triangle(1, 1, 3, 2);
            mesh.mannings_n = {.03, .03};
            buildMeshTopology(mesh);
            InertialEdges edges;
            edges.build(mesh);
            SurfaceStateData surf;
            surf.resize(2, mesh.n_edge_slots());
            SolverOptions2D opts;
            opts.lts_tiers = tiers;
            SubsurfaceConfig cfg;
            cfg.options.authored = true;
            cfg.options.force_closed_form = true;
            cfg.options.closure = GwClosure::SIGMA;
            cfg.options.soil_char = law;
            GwAquiferRow a;
            a.Ks = .01;
            a.zs = 2;
            a.hg0 = 1.5;
            cfg.rows.push_back(a);
            a.scope = 2;
            a.cell = 1;
            a.hg0 = .5;
            cfg.rows.push_back(a);
            SubsurfaceSolver gw;
            std::vector<std::string> warnings;
            ASSERT_EQ(gw.initialize(mesh, edges, opts, {}, 0, cfg, warnings), "");
            RowLayoutLite rows;
            rows.n_species = 1;
            rows.n_pollut = 1;
            rows.names = {"P"};
            gw.initTransport(rows, nullptr, {}, warnings);
            auto& t = gw.transport();
            auto& w = gw.state();
            for (int c = 0; c < 2; ++c) {
                t.sat_mass[c] = w.hg[c] * w.theta_s[c] * 4 * (c + 1);
                t.unsat_mass[c] = w.hu[c] * 4 * (3 - c);
            }
            t.init_mass[0] = t.ledgeredStorage(0);
            const double initial = w.storage();
            w.dt_cell[0] = .1;
            w.dt_cell[1] = .8;
            gw.assignTiers(.1, tiers);
            if (tiers > 1)
                ASSERT_NE(w.tier[0], w.tier[1]);
            for (int step = 1; step <= 160; ++step) {
                for (int tier = 0; tier < tiers; ++tier)
                    if (step % (1 << tier) == 0)
                        gw.fireGwFaces(tier, .1 * (1 << tier));
                for (int tier = 0; tier < tiers; ++tier)
                    if (step % (1 << tier) == 0)
                        gw.fireGwCells(tier, .1 * (1 << tier), surf);
                // Before the coarse owner fires, its peer's accepted face
                // water/mass is still in flight: include both face sides.
                EXPECT_NEAR(w.ledgeredStorage(), initial, 2e-11);
                EXPECT_NEAR(t.ledgeredStorage(0), t.init_mass[0], 2e-11);
                if (step % (1 << (tiers - 1)) == 0) {
                    EXPECT_NEAR(w.continuityResidual(), 0, 2e-11);
                    EXPECT_NEAR(t.residual(0), 0, 2e-11);
                }
            }
            gw.settle(surf);
            EXPECT_NEAR(w.storage(), initial, 2e-11);
            EXPECT_NEAR(w.led_lateral, 0, 1e-12);
            EXPECT_NEAR(t.residual(0), 0, 2e-11);
            EXPECT_GT(std::abs(t.net_lateral[0]) + std::abs(t.internal_recharge[0]), 0);
        }
}

TEST(SigmaConservation, ForcedMovingProfileConvergesWithTimestepRefinement) {
    for (auto law : laws) {
        const auto trajectory = [&](double dt) {
            Rig r;
            r.init(law, 1, 1e-4);
            for (int k = 0; k < int(16 / dt); ++k) {
                r.gw.state().xacc_from_surface[0] += .0004 * dt;
                r.gw.bookSurfaceEt(0, dt, 1e-5, 0);
                r.gw.bookLinkSeepage(0, .0001 * dt);
                r.fire(dt, k * dt);
                r.check();
            }
            std::vector<double> result = r.gw.state().theta_sigma;
            result.push_back(r.gw.state().hg[0] / 2);
            result.push_back(r.gw.state().hu[0] / 2);
            return result;
        };
        const auto reference = trajectory(.00625);
        double prior = 1;
        for (double dt : {.2, .1, .05, .025}) {
            const auto result = trajectory(dt);
            double error = 0;
            for (std::size_t j = 0; j < result.size(); ++j)
                error = std::max(error, std::abs(result[j] - reference[j]));
            EXPECT_LT(error, prior);
            prior = error;
        }
    }
}

TEST(SigmaConservation, PumpingAtLowTablesCannotOverdrawResidualStorage) {
    for (auto law : laws)
        for (double table : {0., .001, 1., 2.}) {
            SCOPED_TRACE(std::to_string(int(law)) + "/table=" + std::to_string(table));
            Rig r;
            r.init(law, table);
            GwResolvedSource source;
            source.cells = {{0, 1}};
            source.flow.constant = -1;
            r.gw.setSources({source});
            for (int k = 0; k < 10; ++k) {
                r.fire(1, k);
                r.check();
            }
            EXPECT_GE(r.gw.state().storage(), 4 * 2 * r.gw.state().theta_r[0] - 1e-12);
            EXPECT_LE(r.gw.state().led_source_out, 10);
        }
}

#include "2d/subsurface/LayerTransport.hpp"
TEST(SigmaConservation, AcceptedReceiptsReproduceEveryLayerWithoutChangingTheHydraulicAnswer) {
    for (double new_length : {0., .05, .8, 1., 1.2}) {
        soil::Params p;
        p.theta_s = .45;
        p.theta_r = .1;
        p.Ks = .01;
        std::vector<double> original{.12, .2, .31, .44}, plain = original, recorded = original;
        sigma::ColumnStep a;
        a.L_old = 1;
        a.L_new = new_length;
        a.dt = .1;
        a.q_in = .02;
        a.q_et = .003;
        a.q0_phys = .001;
        auto b = a;
        sigma::ColumnTransfers transfers;
        b.transfers = &transfers;
        sigma::advanceColumn(p, plain.data(), 4, 1, a);
        sigma::advanceColumn(p, recorded.data(), 4, 1, b);
        EXPECT_EQ(plain, recorded);
        EXPECT_DOUBLE_EQ(a.f_bot, b.f_bot);
        ASSERT_EQ(transfers.faces.size(), 5);
        ASSERT_EQ(transfers.support.size(), 5);
        for (int j = 0; j < 4; ++j) {
            const double reconstructed = transfers.old_water[j] + transfers.faces[j] -
                                         transfers.faces[j + 1] + transfers.compression[j] -
                                         transfers.compression[j + 1] + transfers.support[j] -
                                         transfers.support[j + 1];
            EXPECT_NEAR(reconstructed, transfers.new_water[j], 1e-15);
        }
        EXPECT_NEAR(transfers.compression.back(), b.overflow_to_sat * b.dt, 1e-15);
        EXPECT_NEAR(transfers.support.back(), -b.deficit_from_sat * b.dt, 1e-15);
    }
}
TEST(SigmaConservation, LayerTransportPreservesUniformConcentrationAndExactInventory) {
    // One accepted downward transfer from a 1 m3 store into a 2 m3 store.
    auto r = solveLayerTransport({.75, 2.25}, {7, 14}, {{0, 1, .25}});
    ASSERT_TRUE(r.error.empty()) << r.error;
    EXPECT_NEAR(r.concentration[0], 7, 1e-14);
    EXPECT_NEAR(r.concentration[1], 7, 1e-14);
    EXPECT_NEAR(r.mass[0] + r.mass[1], 21, 1e-14);
    // A strong withdrawal remains nonnegative without clipping or lost mass.
    auto drained = solveLayerTransport({0., 0.}, {7, 0}, {{0, 1, 1}, {1, -1, 1}});
    ASSERT_TRUE(drained.error.empty()) << drained.error;
    EXPECT_NEAR(drained.transferred.back(), 7, 1e-14);
    EXPECT_DOUBLE_EQ(drained.mass[0], 0);
    EXPECT_DOUBLE_EQ(drained.mass[1], 0);
}
TEST(SigmaConservation, DryLayerRetainsMassAndSignedTemperatureIsNotClipped) {
    auto dry = solveLayerTransport({0.}, {3.}, {});
    ASSERT_TRUE(dry.error.empty());
    EXPECT_DOUBLE_EQ(dry.mass[0], 3);
    auto rewet = solveLayerTransport({2.}, dry.mass, {});
    ASSERT_TRUE(rewet.error.empty());
    EXPECT_DOUBLE_EQ(rewet.concentration[0], 1.5);
    auto cold = solveLayerTransport({1., 1.}, {-2., -2.}, {{0, 1, .5}}, true);
    ASSERT_TRUE(cold.error.empty());
    EXPECT_LT(cold.mass[0], 0);
    EXPECT_LT(cold.mass[1], 0);
    EXPECT_NEAR(cold.mass[0] + cold.mass[1], -4, 1e-14);
    EXPECT_FALSE(solveLayerTransport({1.}, {-1.}, {}).error.empty());
}

TEST(SigmaConservation, ImplicitLayerBreakthroughConvergesToIndependentRetardedColumnSolution) {
    for (double retardation : {1., 3.}) {
        std::vector<double> errors;
        for (int refinements : {20, 40, 80}) {
            const double end = 2 * retardation, dt = end / refinements;
            std::vector<double> mass(4, 0), capacity(4, retardation);
            for (int step = 0; step < refinements; ++step) {
                auto rhs = mass;
                rhs[0] += dt;
                std::vector<openswmm::twoD::LayerTransportMove> moves;
                for (int j = 0; j < 4; ++j)
                    moves.push_back({j, j == 3 ? -1 : j + 1, dt});
                const auto result = openswmm::twoD::solveLayerTransport(capacity, rhs, moves);
                ASSERT_TRUE(result.error.empty()) << result.error;
                mass = result.mass;
            }
            double error = 0;
            // Four well-mixed equal-volume reactors: exact step response is
            // a Poisson tail. Sorption multiplies residence time by R.
            double sum = 0, term = 1;
            for (int j = 0; j < 4; ++j) {
                if (j)
                    term *= 2. / j;
                sum += term;
                const double expected = 1 - std::exp(-2.) * sum;
                error += std::abs(mass[j] / retardation - expected);
            }
            errors.push_back(error / 4);
        }
        EXPECT_LT(errors.back(), .02);
        EXPECT_GT(errors[0] / errors[1], 1.8);
        EXPECT_GT(errors[1] / errors[2], 1.8);
    }
}

TEST(SigmaConservation, PreparedTrialsMatchEveryOutputBitAcrossLawsAndMovingGeometries) {
    const auto exact = [](double a, double b) {
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a), std::bit_cast<std::uint64_t>(b));
    };
    const auto vector_exact = [&](const auto& a, const auto& b) {
        ASSERT_EQ(a.size(), b.size());
        for (std::size_t j = 0; j < a.size(); ++j)
            exact(a[j], b[j]);
    };
    sigma::ColumnPreparation prepared;
    for (auto law : laws)
        for (bool capillary : {false, true})
            for (bool euler : {false, true})
                for (int m : {1, 4, 12})
                    for (double velocity : {-.2, -0., 0., .2})
                        for (double old_length : {0., .0001, .5, 2.}) {
                            SCOPED_TRACE(std::to_string(int(law)) + "/" +
                                         std::to_string(capillary) + "/" + std::to_string(euler) +
                                         "/" + std::to_string(m) + "/" +
                                         std::to_string(old_length));
                            soil::Params p;
                            p.law = law;
                            p.Ks = .01;
                            // Strided old state includes clamped endpoints and untouched padding.
                            std::vector<double> original(3 * m, -123.);
                            for (int j = 0; j < m; ++j)
                                original[3 * j] =
                                    p.theta_r - .02 + (p.theta_s - p.theta_r + .04) * (j + .5) / m;
                            sigma::ColumnStep inputs;
                            inputs.L_old = old_length;
                            inputs.dt = .1;
                            inputs.forward_euler = euler;
                            inputs.grid_rate = velocity;
                            inputs.capillary = capillary;
                            inputs.q_in = .02;
                            inputs.q_et = .003;
                            inputs.q0_phys = -.001;
                            std::vector<double> contacts(m, .00001);
                            inputs.layer_inflow = &contacts;
                            sigma::prepareColumn(p, original.data(), m, 3, inputs, prepared);
                            // Reuse one preparation across falling, rising and collapsed trials.
                            for (bool capture : {false, true})
                                for (double handover : {-1., .2})
                                    for (double length : {0., .0001, .05, .5, 1., 2., 3.}) {
                                        auto plain = original, cached = original;
                                        auto a = inputs, b = inputs;
                                        a.L_new = b.L_new = length;
                                        a.handover_theta = b.handover_theta = handover;
                                        sigma::ColumnTransfers ar, br;
                                        if (capture) {
                                            a.transfers = &ar;
                                            b.transfers = &br;
                                        }
                                        sigma::advanceColumn(p, plain.data(), m, 3, a);
                                        sigma::advanceColumn(p, cached.data(), m, 3, b, prepared);
                                        vector_exact(plain, cached);
                                        const double av[] = {
                                            a.f_top,           a.rejected,         a.f_bot,
                                            a.et_taken,        a.theta_bot,        a.dt_limit,
                                            a.overflow_to_sat, a.deficit_from_sat, a.et_stress};
                                        const double bv[] = {
                                            b.f_top,           b.rejected,         b.f_bot,
                                            b.et_taken,        b.theta_bot,        b.dt_limit,
                                            b.overflow_to_sat, b.deficit_from_sat, b.et_stress};
                                        for (int k = 0; k < 9; ++k)
                                            exact(av[k], bv[k]);
                                        exact(ar.old_length, br.old_length);
                                        exact(ar.new_length, br.new_length);
                                        exact(ar.infiltration, br.infiltration);
                                        exact(ar.evaporation, br.evaporation);
                                        vector_exact(ar.old_water, br.old_water);
                                        vector_exact(ar.new_water, br.new_water);
                                        vector_exact(ar.faces, br.faces);
                                        vector_exact(ar.compression, br.compression);
                                        vector_exact(ar.support, br.support);
                                        vector_exact(ar.grid, br.grid);
                                        vector_exact(ar.contacts, br.contacts);
                                    }
                        }
}

TEST(SoilRetention, SuctionInvertsEffectiveSaturationDownToAMillimetre) {
    // Russo's inverse has no closed form. Started from -ln t alone it was wrong by 69 % at 1 cm
    // and 14x at 1 mm (2026-11-19); the closed-form laws are the control.
    for (auto law : laws)
        for (double alpha : {.5, 2., 10.})
            for (int k = -30; k <= 15; ++k) {
                soil::Params p;
                p.law = law;
                p.alpha = alpha;
                const double psi = std::pow(10., k / 10.);
                if ((law == SoilChar::BROOKS_COREY && psi <= p.psi_b) || alpha * psi > 18)
                    continue; // saturated inside the fringe, or at a retention floor
                const double se = soil::effectiveSaturation(p, psi);
                if (se >= 1. - 1e-12)
                    continue; // read as saturated
                SCOPED_TRACE(std::to_string(int(law)) + "/" + std::to_string(alpha) + "/" +
                             std::to_string(psi));
                // Se carries 1 - Se to roundoff, which bounds any inverse near saturation.
                EXPECT_NEAR(soil::suctionAtSaturation(p, se), psi,
                            (1e-9 + 1e-15 / (1. - se)) * psi);
            }
}

TEST(SigmaTableFlux, HydrostaticProfileHasNoFluxAcrossTheTable) {
    // With capillary diffusion, Darcy from the bottom layer centre to psi = 0 at the table
    // vanishes on the seeded profile, a Brooks-Corey bottom layer inside the capillary fringe
    // included; the unit-gradient K(psi_bot) used before 2026-11-19 drained it. The kinematic
    // column (no capillary diffusion) keeps free drainage.
    for (auto law : laws)
        for (int m : {2, 8, 32})
            for (double L : {.5, 2., 6.}) {
                soil::Params p;
                p.law = law;
                SCOPED_TRACE(std::to_string(int(law)) + "/" + std::to_string(m) + "/" +
                             std::to_string(L));
                std::vector<double> theta(3 * m, -1.);
                sigma::seedHydrostatic(p, theta.data(), m, 3, L);
                EXPECT_LE(std::abs(sigma::tableFlux(p, theta.data(), m, 3, L, true)), 1e-9 * p.Ks);
                const double se = (theta[3 * (m - 1)] - p.theta_r) / (p.theta_s - p.theta_r);
                EXPECT_EQ(sigma::tableFlux(p, theta.data(), m, 3, L, false),
                          soil::conductivity(p, soil::suctionAtSaturation(p, se)));
            }
}

/**
 * @brief Advance a packed capillary (S2) column whose table does not move.
 * @param[in] p Soil law.
 * @param[in,out] theta Packed layer water contents.
 * @param[in] L Column thickness, m.
 * @param[in] dt Step, s.
 * @param[in] q_in Offered infiltration, m/s.
 * @return The step record.
 */
static sigma::ColumnStep stepFixedCapillary(const soil::Params& p, std::vector<double>& theta,
                                            double L, double dt, double q_in) {
    sigma::ColumnStep st;
    st.L_old = st.L_new = L;
    st.dt = dt;
    st.q_in = q_in;
    st.capillary = true;
    sigma::advanceColumn(p, theta.data(), int(theta.size()), 1, st);
    return st;
}

/**
 * @brief Layer average over heights [a, b] above the table of K/Ks in Srivastava & Yeh's (1991)
 * solution for a Gardner soil: steady flux qA, then qB from t = 0, K = Ks at the table, flux
 * boundary at height L. All lengths are alpha*z and t = alpha Ks t/(theta_s - theta_r).
 *
 * K* = qB + (1 - qB) e^-z + e^(-z/2 - t/4) sum c_n sin(l_n z) e^(-l_n^2 t), tan(l L) = -2 l,
 * c_n = 2 (qA - qB) sin(l_n L) e^(L/2) / (1/2 + 2 l_n^2) / (L/2 - sin(2 l_n L)/(4 l_n)).
 * Checked against a fine Crank-Nicolson solution of the same equation to 1e-7
 * (tests/output/gw2d_clock_2026-11-19/sigma_s2/check_srivastava_yeh.py).
 */
static double srivastavaYeh(double L, double qA, double qB, double t, double a, double b) {
    const auto steady = [&](double q) {
        return q * (b - a) + (1 - q) * (std::exp(-a) - std::exp(-b));
    };
    if (t <= 0)
        return steady(qA) / (b - a);
    double sum = steady(qB);
    for (int k = 1; k <= 80; ++k) {
        const auto g = [&](double l) { return std::sin(l * L) + 2 * l * std::cos(l * L); };
        double lo = (k - .5) * std::numbers::pi / L, hi = k * std::numbers::pi / L;
        for (int it = 0; it < 200; ++it) {
            const double mid = .5 * (lo + hi);
            ((g(lo) > 0) == (g(mid) > 0) ? lo : hi) = mid;
        }
        const double l = .5 * (lo + hi);
        const double c = 2 * (qA - qB) * std::sin(l * L) * std::exp(L / 2) / (.5 + 2 * l * l) /
                         (L / 2 - std::sin(2 * l * L) / (4 * l));
        const auto primitive = [&](double z) {
            return std::exp(-z / 2) * (-.5 * std::sin(l * z) - l * std::cos(l * z)) / (.25 + l * l);
        };
        sum += std::exp(-t / 4 - l * l * t) * c * (primitive(b) - primitive(a));
    }
    return sum / (b - a);
}

TEST(SigmaImplicitColumn, HydrostaticColumnStaysAtRestForEveryLaw) {
    // S2 gate G1. Every face of the capillary column vanishes on a hydrostatic profile, the table
    // face and a Brooks-Corey fringe included, so a column seeded at rest holds it to roundoff.
    // The explicit capillary sweep it replaced moved the probe deck's table 7-15 cm in 12 h.
    double worst = 0;
    for (auto law : laws)
        for (int m : {2, 8, 32})
            for (double L : {.5, 2., 6.})
                for (double dt : {60., 3600.}) {
                    SCOPED_TRACE(std::to_string(int(law)) + "/" + std::to_string(m) + "/" +
                                 std::to_string(L) + "/" + std::to_string(dt));
                    soil::Params p;
                    p.law = law;
                    std::vector<double> theta(m);
                    sigma::seedHydrostatic(p, theta.data(), m, 1, L);
                    const auto start = theta;
                    double to_table = 0;
                    for (int k = 0; k < int(43200 / dt); ++k) {
                        const auto st = stepFixedCapillary(p, theta, L, dt, 0.);
                        to_table += (st.f_bot + st.overflow_to_sat - st.deficit_from_sat) * dt;
                    }
                    double drift = std::abs(to_table);
                    for (int j = 0; j < m; ++j)
                        drift = std::max(drift, std::abs(theta[j] - start[j]) * L / m);
                    EXPECT_LE(drift, 1e-12);
                    worst = std::max(worst, drift);
                }
    std::ostringstream drift;
    drift << worst;
    RecordProperty("max_rest_drift_m", drift.str());
}

TEST(SigmaImplicitColumn, DrySoilOverATableNearTheGroundIsSolvedInOneStep) {
    // Two columns a full manhole left in clay: the table rose to within 3 cm of the ground faster
    // than the soil could wet. Newton stalled for some tables and the step was halved there, which
    // gave another answer than the full step 1e-6 m lower.
    const struct {
        double Ks, theta_s, theta_r, alpha, n, L, dt, supply;
        std::vector<double> theta;
    } cases[] = {{1.389e-6,
                  .41,
                  .095,
                  1.9,
                  1.31,
                  .0291349,
                  5.,
                  .138552,
                  {.319961, .320068, .320174, .320279, .320394, .320754, .327844, .382309}},
                 {5.556e-7,
                  .38,
                  .068,
                  .8,
                  1.09,
                  .0215595,
                  1.9179,
                  .00508635,
                  {.362745, .362756, .362764, .362779, .362869, .363717, .369629, .379101}}};
    for (const auto& c : cases) {
        SCOPED_TRACE(c.L);
        soil::Params p;
        p.law = SoilChar::VAN_GENUCHTEN;
        p.Ks = c.Ks;
        p.theta_s = c.theta_s;
        p.theta_r = c.theta_r;
        p.alpha = c.alpha;
        p.vg_n = c.n;
        double before = 0.;
        for (int k = 0; k <= 1000; ++k) { // thinner and thinner, down to 40 % of the old column
            sigma::ColumnStep st;
            st.L_old = c.L;
            st.L_new = c.L * (1. - .0006 * k);
            st.dt = c.dt;
            st.q0_min = -c.supply / c.dt;
            st.handover_theta = c.theta.back();
            st.capillary = true;
            auto theta = c.theta;
            sigma::advanceColumn(p, theta.data(), int(theta.size()), 1, st);
            ASSERT_EQ(st.implicit_solves, 1) << k;
            const double taken = -st.table_flux * c.dt; // m, from the table
            if (k > 0)
                ASSERT_NEAR(taken, before, 1e-5) << k;
            before = taken;
        }
    }
}

TEST(SigmaImplicitColumn, GardnerInfiltrationConvergesToSrivastavaYeh) {
    // S2 gate G2: a Gardner column over a fixed table, steady and then wetted at 0.9 Ks, against
    // the analytical solution of the linearized Richards equation (Srivastava & Yeh 1991,
    // WRR 27(5)) at t* = 1. "moist": alpha*L = 4 from 0.1 Ks; "dry": alpha*L = 10 from rest, a
    // front entering soil at K/Ks = 5e-5. Backward Euler in time and a second-order flux in
    // space: refining the layers and the step together halves the error. At 8 layers the
    // arithmetic face mean is 3.7 % off on the dry case; a harmonic mean blocks the front and
    // is 13 % off (2026-11-19).
    struct Case {
        const char* name;
        double alpha, qA, bound8;
    };
    for (const Case c : {Case{"moist", 2., .1, .02}, Case{"dry", 5., 0., .05}}) {
        SCOPED_TRACE(c.name);
        soil::Params p;
        p.law = SoilChar::GARDNER;
        p.alpha = c.alpha;
        const double L = 2, span = p.theta_s - p.theta_r, qB = .9, t_star = 1;
        const double t_end = t_star * span / (p.alpha * p.Ks);
        const auto error = [&](int m, int steps) {
            const double dz = p.alpha * L / m; // dimensionless layer
            const auto layer = [&](int j, double t) {
                const double top = p.alpha * L - j * dz;
                return p.theta_r + span * srivastavaYeh(p.alpha * L, c.qA, qB, t, top - dz, top);
            };
            std::vector<double> theta(m);
            for (int j = 0; j < m; ++j)
                theta[j] = layer(j, 0);
            for (int k = 0; k < steps; ++k)
                stepFixedCapillary(p, theta, L, t_end / steps, qB * p.Ks);
            double worst = 0;
            for (int j = 0; j < m; ++j)
                worst = std::max(worst, std::abs(theta[j] - layer(j, t_star)) / span);
            return worst;
        };
        double previous = 0;
        for (int m : {8, 16, 32, 64}) {
            const double e = error(m, 2 * m);
            RecordProperty(std::string("srivastava_yeh_") + c.name + "_error_m" + std::to_string(m),
                           std::to_string(e));
            if (m == 8)
                EXPECT_LT(e, c.bound8);
            if (previous > 0)
                EXPECT_GT(previous / e, 1.6) << m;
            previous = e;
        }
    }
}

TEST(SigmaImplicitColumn, MovingColumnsConserveWaterAndBalanceTheirReceipts) {
    // Water is taken from the solved fluxes, so the column balances to roundoff whatever the
    // geometry, forcing or table bound; the receipts transport replays reproduce every layer.
    std::mt19937 random(20261119);
    std::uniform_real_distribution<double> unit(0., 1.);
    for (auto law : laws)
        for (int m : {1, 3, 8})
            for (int trial = 0; trial < 40; ++trial) {
                SCOPED_TRACE(std::to_string(int(law)) + "/" + std::to_string(m) + "/" +
                             std::to_string(trial));
                soil::Params p;
                p.law = law;
                std::vector<double> theta(m), contacts(m);
                for (int j = 0; j < m; ++j) {
                    theta[j] = p.theta_r + (p.theta_s - p.theta_r) * unit(random);
                    contacts[j] = trial % 3 ? 0. : .002 * unit(random);
                }
                sigma::ColumnStep st;
                st.L_old = trial % 7 ? .05 + 3 * unit(random) : 0.;
                st.L_new = trial % 5 ? std::max(0., st.L_old + (unit(random) - .5)) : 0.;
                st.dt = std::pow(10., 1 + 3 * unit(random));
                st.q_in = trial % 2 ? 1e-4 * unit(random) : 0.;
                st.q_et = trial % 4 ? 1e-7 * unit(random) : 0.;
                st.handover_theta = trial % 2 ? -1. : p.theta_s - .2 * unit(random);
                st.q0_min = trial % 3 == 1 ? 0. : (trial % 3 == 2 ? -1e-7 : -1e300);
                st.layer_inflow = &contacts;
                st.capillary = true;
                st.layers = trial % 4 == 3 ? 1.6 : 1.; // equal and graded layers
                const std::vector<double> share = sigma::grid(m, st.layers).d;
                sigma::ColumnTransfers r;
                st.transfers = &r;
                const auto before = theta;
                sigma::advanceColumn(p, theta.data(), m, 1, st);
                double old_water = 0, new_water = 0, contact = 0;
                for (int j = 0; j < m; ++j) {
                    const double dz0 = st.L_old * share[j], dz1 = st.L_new * share[j];
                    old_water += before[j] * dz0;
                    new_water += dz1 > 0 ? theta[j] * dz1 : 0;
                    contact += contacts[j];
                    EXPECT_GE(theta[j], p.theta_r - 1e-13);
                    EXPECT_LE(theta[j], p.theta_s + 1e-13);
                    const double replay = r.old_water[j] + r.contacts[j] + r.faces[j] -
                                          r.faces[j + 1] + r.compression[j] - r.compression[j + 1] +
                                          r.support[j] - r.support[j + 1];
                    // To the roundoff of the terms summed: a column started from zero thickness
                    // books face and compression receipts of tens of metres that cancel.
                    const double terms = std::abs(r.old_water[j]) + std::abs(r.contacts[j]) +
                                         std::abs(r.faces[j]) + std::abs(r.faces[j + 1]) +
                                         std::abs(r.compression[j]) +
                                         std::abs(r.compression[j + 1]) + std::abs(r.support[j]) +
                                         std::abs(r.support[j + 1]);
                    EXPECT_NEAR(r.new_water[j], replay, 1e-14 * (1 + std::abs(replay) + terms))
                        << "faces " << r.faces[j] << " / " << r.faces[j + 1] << " compression "
                        << r.compression[j] << " / " << r.compression[j + 1] << " support "
                        << r.support[j] << " / " << r.support[j + 1] << " L " << st.L_old << " -> "
                        << st.L_new << " dt " << st.dt << " solves " << st.implicit_solves
                        << " iterations " << st.newton_iterations;
                }
                const double through =
                    (st.f_top - st.et_taken - st.f_bot - st.overflow_to_sat + st.deficit_from_sat) *
                    st.dt;
                EXPECT_NEAR(new_water, old_water + contact + through,
                            1e-13 * (1 + old_water + contact + std::abs(through)));
                EXPECT_NEAR(r.faces[0], (st.f_top - st.et_taken) * st.dt,
                            1e-15 * (1 + std::abs(r.faces[0])));
                EXPECT_GE(st.rejected, 0.);
                EXPECT_LE(st.f_top, st.q_in * (1 + 1e-15));
                if (st.q0_min > -1e300)
                    EXPECT_GE(st.table_flux, st.q0_min - 1e-20);
            }
}

// A Brooks-Corey column 0.3 m long with a 0.2 m air-entry suction is saturated at its foot. When
// the saturated zone gains water the table must rise by the gain over the column's yield at its
// top. With a table face that could only pass water down (GW_ET without capillary rise) the
// column could not be wetted from below, the water balance had no slope, and the settlement put
// the table a fringe higher (0.28 m in one firing on the mixed clock fixture).
TEST(SigmaImplicitColumn, GradedLayersFollowAMovingTableToSecondOrder) {
    // Nothing flows (Ks is nil), so the water at each elevation stays where it is while the table
    // and the layers move 0.1 mm. Handing the donor layer's mean across the moving faces instead of
    // the content at the face halves this error per doubling of the layers, not quarters it, and
    // lowered a drained table 5 to 27 % too far with 16 layers.
    soil::Params p;
    p.Ks = 1e-20;
    for (double shift : {1e-4, -1e-4}) {
        const auto error = [&](int m) {
            sigma::ColumnStep st;
            st.L_old = 2.;
            st.L_new = 2. + shift;
            st.dt = 60.;
            st.capillary = true;
            st.layers = sigma::layerGrowth(m, .16 / m);
            const auto g = sigma::grid(m, st.layers);
            EXPECT_FALSE(g.equal);
            const auto mean = [&](double L, int j) { // of the resting profile, over layer j
                double sum = 0;
                for (int k = 0; k < 200; ++k)
                    sum += soil::waterContent(p, 2. - L * (g.e[j] + g.d[j] * (k + .5) / 200));
                return sum / 200;
            };
            std::vector<double> theta(m);
            for (int j = 0; j < m; ++j)
                theta[j] = mean(2., j);
            sigma::advanceColumn(p, theta.data(), m, 1, st);
            double sum = 0;
            for (int j = 0; j + 1 < m; ++j) // the last layer takes the table's own handover
                sum += std::abs(theta[j] - mean(st.L_new, j)) * g.d[j];
            return sum;
        };
        const double coarse = error(32), fine = error(64);
        EXPECT_LT(fine, coarse / 3) << shift << ": " << coarse << " -> " << fine;
    }
}

TEST(SigmaImplicitColumn, FringeColumnGainingTableWaterRisesByItsYieldUnderEveryEtMode) {
    for (const char* et : {"NONE", "BOUNDARY_ET", "CAPILLARY_RISE", "BOTH"}) {
        SCOPED_TRACE(et);
        Rig r;
        r.init(SoilChar::BROOKS_COREY, 1.7, .01, {}, true, 4, et);
        GwResolvedSource source;
        source.cells = {{0, 1}};
        source.flow.times = {0, 100};
        source.flow.values = {1e-6, 1e-6}; // 2.5e-7 m/s over the 4 m2 cell
        r.gw.setSources({source});
        const auto& s = r.gw.state();
        const double start = s.hg[0];
        ASSERT_DOUBLE_EQ(s.theta_sigma.back(), s.theta_s[0]); // the foot is in the fringe
        ASSERT_LT(s.theta_sigma.front(), s.theta_s[0]);
        for (int k = 0; k < 10; ++k) {
            r.fire(1, k);
            r.check();
        }
        EXPECT_GT(s.hg[0], start);
        EXPECT_LT(s.hg[0] - start, 1e-3); // 2.5e-6 m of water
        EXPECT_GT(s.led_source_in, 0);
    }
}
TEST(SigmaImplicitColumn, DrySoilOverATableThatRoseFastAlwaysSettles) {
    // What a full manhole leaves in the cell over it: the table within 0.5 m of the ground under
    // soil that has not wetted yet. Where the column's solve fails it halves its step, and when it
    // did so for one trial table and not for the next, no table closed the balance.
    const struct {
        double Ks, theta_s, theta_r, alpha, n;
    } soils[] = {{1.389e-6, .41, .095, 1.9, 1.31}, // clay loam, clay, silt loam, sandy loam
                 {5.556e-7, .38, .068, .8, 1.09},
                 {1.25e-6, .45, .067, 2., 1.41},
                 {1.222e-5, .41, .065, 7.5, 1.89}};
    std::mt19937 draw(7);
    const auto between = [&](double a, double b) { return a + (b - a) * (draw() / 4294967296.); };
    const auto scaled = [&](double a, double b) { return a * std::pow(b / a, between(0., 1.)); };
    int stops = 0;
    for (int m : {8, 16}) {
        Rig r;
        r.init(SoilChar::VAN_GENUCHTEN, 1., .01, {}, true, m, "NONE");
        auto& s = r.gw.state();
        for (const auto& soil : soils)
            for (int k = 0; k < 1500; ++k) {
                soil::Params p;
                p.law = SoilChar::VAN_GENUCHTEN;
                s.Ks[0] = p.Ks = soil.Ks;
                s.theta_s[0] = p.theta_s = soil.theta_s;
                s.theta_r[0] = p.theta_r = soil.theta_r;
                s.alpha[0] = p.alpha = soil.alpha;
                s.vg_n[0] = p.vg_n = soil.n;
                const double L = scaled(2e-3, .5), drier = between(0., 1.5), dt = scaled(.1, 60.);
                for (int j = 0; j < m; ++j) {
                    const double u = between(0., 1.), rest = (m - j - .5) * L / m;
                    s.theta_sigma[j] = soil::waterContent(p, rest + drier * (1. - u * u * u * u) *
                                                                        (j + 1 < m ? 1. : .3));
                }
                std::sort(s.theta_sigma.begin(), s.theta_sigma.end());
                s.hg[0] = s.zs[0] - L;
                s.hu[0] = sigma::columnStorage(s.theta_sigma.data(), m, 1, L);
                const double gain = scaled(1e-6, 3e-3); // m, from the manhole
                s.nacc[0] = -gain * s.area[0];
                const double held = s.hu[0] + s.theta_s[0] * s.hg[0];
                try {
                    r.fire(dt);
                } catch (const std::exception& e) {
                    ++stops;
                    continue;
                }
                if (s.hg[0] < s.zs[0])
                    ASSERT_NEAR(s.hu[0] + s.theta_s[0] * s.hg[0], held + gain, 1e-12) << k;
            }
    }
    EXPECT_EQ(stops, 0);
}

// SIGMA_LAYERS MOVING, one column over a table 2 m down in 5 m of soil.
struct MovingColumn {
    soil::Params p;
    double zs = 5., L = 2.;
    std::vector<double> theta, edge, slope;
    MovingColumn(const soil::Params& law, int m) : p(law), theta(m), edge(m), slope(m) {
        sigma::seedMoving(p, theta.data(), edge.data(), slope.data(), m, L);
    }
    double water() const {
        sigma::Layers layers;
        layers.edge = edge.data();
        layers.stride = 1;
        return sigma::columnStorage(theta.data(), static_cast<int>(theta.size()), 1, L, layers) +
               p.theta_s * (zs - L);
    }
    // One update; `external` metres of water reach the table from elsewhere. Checks the balance.
    sigma::ColumnStep advance(double dt, double rain, double external, double pond = 0.) {
        const double before = water();
        double table = 0., deep = 0.;
        sigma::ColumnStep st;
        st.L_old = L;
        st.dt = dt;
        st.q_in = rain;
        st.pond = pond;
        EXPECT_TRUE(sigma::advanceMoving(p, theta.data(), edge.data(), slope.data(),
                                         static_cast<int>(theta.size()), zs, external, deep, st,
                                         table));
        L = zs - table;
        EXPECT_NEAR(water() - before, st.f_top * dt + external, 1e-13 * before);
        return st;
    }
};
soil::Params bellingeSoil() {
    soil::Params p;
    p.law = SoilChar::VAN_GENUCHTEN;
    p.Ks = 2.6 / 3.6e6;
    p.theta_s = .41;
    p.theta_r = .095;
    p.alpha = 1.9;
    p.vg_n = 1.31;
    return p;
}

TEST(SigmaMovingColumn, HydrostaticColumnStaysAtRestForEveryLaw) {
    for (const SoilChar law :
         {SoilChar::GARDNER, SoilChar::RUSSO, SoilChar::BROOKS_COREY, SoilChar::VAN_GENUCHTEN}) {
        auto p = bellingeSoil();
        p.law = law;
        p.psi_b = .2;
        p.lambda = .5;
        MovingColumn c(p, 8);
        for (int k = 0; k < 200; ++k)
            c.advance(300., 0., 0.);
        EXPECT_NEAR(c.L, 2., .01) << static_cast<int>(law);
        const auto edge = c.edge;
        c.advance(300., 0., 0.);
        for (std::size_t j = 0; j < edge.size(); ++j)
            EXPECT_NEAR(c.edge[j], edge[j], .01) << static_cast<int>(law) << " layer " << j;
    }
}

TEST(SigmaMovingColumn, LayersOfAColumnAtRestSettle) {
    // Where next to nothing flows, how that little is spread must not move the layers.
    for (const double deep : {.5, 2., 4.}) {
        SCOPED_TRACE(deep);
        MovingColumn c(bellingeSoil(), 8);
        c.L = deep;
        sigma::seedMoving(c.p, c.theta.data(), c.edge.data(), c.slope.data(), 8, deep);
        for (int k = 0; k < 100; ++k)
            c.advance(300., 0., 0.);
        const auto edge = c.edge;
        double furthest = 0.;
        for (int k = 0; k < 200; ++k) {
            c.advance(300., 0., 0.);
            for (std::size_t j = 0; j < edge.size(); ++j)
                furthest = std::max(furthest, std::fabs(c.edge[j] - edge[j]));
        }
        EXPECT_LT(furthest, .02);
        EXPECT_NEAR(c.L, deep, 1e-3);
    }
}

TEST(SigmaMovingColumn, LightRainFarAboveTheTableLeavesItWhereItIs) {
    // The rain wets the top decimetres of two. An independent solution on a 1 cm grid keeps the
    // table within 0.1 mm for these ten days: layers drawn to the rain must not move it.
    MovingColumn c(bellingeSoil(), 8);
    double furthest = 0.;
    for (int day = 0; day < 10; ++day) {
        const double rain = day == 0 ? 8e-3 : day == 3 ? 10e-3 : 0.;
        for (int k = 0; k < 288; ++k) {
            c.advance(300., rain / 86400., 0.);
            furthest = std::max(furthest, std::fabs(c.L - 2.));
        }
    }
    EXPECT_LT(furthest, 3e-3);
}

TEST(SigmaMovingColumn, WaterReachingTheTableUnderAThickBottomLayerMovesItByItsYield) {
    // Rain draws the layers to the ground and leaves a bottom layer of decimetres. A little water
    // from the side must then raise the table a little, not by what carries it through that layer.
    MovingColumn c(bellingeSoil(), 8);
    for (int k = 0; k < 60; ++k)
        c.advance(60., 3. / 3.6e6, 0.);
    ASSERT_GT(1. - c.edge[6], .15);
    const double L = c.L;
    c.advance(80., 0., 7e-6);
    EXPECT_LT(c.L, L);
    EXPECT_NEAR(c.L, L, .01);
}

TEST(SigmaMovingColumn, ABurstOfRainEntersInLongUpdatesAsInShortOnes) {
    // 5.2 mm in 34 minutes, more than the soil takes. A solve that did not converge under the
    // pond once counted as a full soil and let nothing in.
    for (const int m : {8, 16, 32}) {
        const auto taken = [&](int updates) {
            MovingColumn c(bellingeSoil(), m);
            const double before = c.water();
            double pond = 0.;
            for (int k = 0; k < updates; ++k) {
                const double dt = 2040. / updates;
                pond += c.advance(dt, 5.2e-3 / 2040., 0., pond).rejected * dt;
            }
            return c.water() - before;
        };
        const double fine = taken(340);
        for (const int updates : {1, 2, 3, 5, 34})
            EXPECT_NEAR(taken(updates), fine, .1 * fine) << m << " layers, " << updates;
    }
}

TEST(SigmaMovingColumn, WaterStandingOnTheGroundDoesNotGatherTheLayersThere) {
    // Short updates offer little of the water that stands on the ground. Placing the layers for all
    // of it left none for the wetting front, and the soil took in too much.
    const auto taken = [](int m) {
        MovingColumn c(bellingeSoil(), m);
        for (int k = 0; k < 90; ++k)
            c.advance(20., .4e-3 / 3600., 0.);
        const double before = c.water();
        for (int k = 0; k < 360; ++k)
            c.advance(10., 2.5e-6, 0., 5e-3); // 0.025 mm of a 5 mm pond
        return c.water() - before;
    };
    const double fine = taken(64);
    EXPECT_NEAR(taken(8), fine, .03 * fine);
}

TEST(SigmaMovingColumn, LayersReachTheGroundWithinTheUpdateThatBringsTheRain) {
    // A column of the Bellinge model before a burst: dry weather has left its layers a centimetre
    // thick 1.5 m down and 22 cm at the ground. Stopping them on the way let in a third of this.
    MovingColumn c(bellingeSoil(), 16);
    c.L = 2.;
    c.theta = {.29846, .30803, .32554, .34487, .3558,  .36042, .36338, .36563,
               .36754, .37026, .37415, .37833, .38535, .39625, .4046,  .40868};
    c.edge = {.10782, .30805, .54917, .67417, .71393, .73624, .75182, .76406,
              .77494, .79616, .81911, .84188, .89212, .95036, .97676, 1.};
    c.slope.assign(16, 1.);
    const double before = c.water();
    c.advance(2040., 5.6e-3 / 2040., 0.);
    EXPECT_LT(c.edge[0] * c.L, .05);
    EXPECT_NEAR(c.water() - before, 4.2e-3, .4e-3); // 340 updates of 6 s: 4.2 mm
}

TEST(SigmaMovingColumn, RainAfterADryTimeEntersInOneLongUpdateAsInManyShortOnes) {
    // Dry weather leaves a top layer of decimetres. When the rain starts depends on the clock, so
    // one update over all of it must take in what many short ones do.
    const auto taken = [](int updates) {
        MovingColumn c(bellingeSoil(), 8);
        for (int k = 0; k < 8; ++k)
            c.advance(2048., 0., -1e-3); // the table drains
        EXPECT_GT(c.edge[0] * c.L, .25);
        double in = 0., pond = 0.;
        for (int k = 0; k < updates; ++k) {
            const double dt = 2048. / updates;
            const auto st = c.advance(dt, 7e-3 / 2048., 0., pond);
            in += st.f_top * dt;
            pond += st.rejected * dt;
        }
        return in;
    };
    const double fine = taken(256);
    for (const int updates : {1, 2, 4, 16})
        EXPECT_NEAR(taken(updates), fine, .06 * fine) << updates;
}

TEST(SigmaMovingColumn, AWetUpdateTakesFewPiecesAndLetsTheSameRainIn) {
    // 60 s and the rest of 300 s; a longer update needs a piece between them.
    const auto storm = [](double dt, int& solves) {
        MovingColumn c(bellingeSoil(), 8);
        const double start = c.water();
        for (double t = 0.; t < 3600.; t += dt)
            solves = c.advance(dt, 2e-7, 0.).implicit_solves;
        return c.water() - start;
    };
    int five = 0, ten = 0;
    EXPECT_NEAR(storm(300., five), 3600. * 2e-7, 1e-9); // gentle rain all enters
    EXPECT_NEAR(storm(600., ten), 3600. * 2e-7, 1e-9);
    EXPECT_EQ(five, 2);
    EXPECT_EQ(ten, 3);
    const auto burst = [](double dt) {
        MovingColumn c(bellingeSoil(), 8);
        const double start = c.water();
        double pond = 0.;
        for (double t = 0.; t < 3600.; t += dt) {
            const auto st = c.advance(dt, 1e-5 + pond / dt, 0.);
            pond = st.rejected * dt;
        }
        return c.water() - start;
    };
    const double fine = burst(10.);
    EXPECT_NEAR(burst(300.), fine, .03 * fine);
}

TEST(SigmaMovingColumn, ATableThatGoesDownAndUpAgainCarriesNoWaterDown) {
    // 0.1 mm taken from the table and given back moves it by about 10 cm, across several of its
    // thin layers. However many there are, it comes back to where it was.
    for (const int m : {8, 16, 32}) {
        MovingColumn c(bellingeSoil(), m);
        for (int k = 0; k < 200; ++k)
            c.advance(300., 0., k % 2 ? 1e-4 : -1e-4);
        EXPECT_NEAR(c.L, 2., .05) << m << " layers";
    }
}

TEST(SigmaMovingColumn, ATableDrawnFastAtAManholeFallsAsFineRichardsSays) {
    // No rain and a pipe under the table that draws Ks (table - pipe) / 2.5 m, held over each
    // update: the table falls more than a metre on millimetres of water. A fixed-grid Richards
    // solver gives the table and the water drained after 4 h.
    struct Pipe {
        double height, table, drained;
    };
    for (const Pipe& pipe : {Pipe{.624, 1.675, 5.31e-3}, Pipe{1.5, 2.330, 4.19e-3}})
        for (const int m : {8, 16})
            for (const double dt : {512., 128., 32., 8.}) {
                MovingColumn c(bellingeSoil(), m);
                double drained = 0.;
                for (double t = 0.; t < 14400. - 1e-6 && !HasFatalFailure(); t += dt) {
                    const double h = std::min(dt, 14400. - t);
                    const double out = c.p.Ks * std::max(0., c.zs - c.L - pipe.height) / 2.5 * h;
                    c.advance(h, 0., -out);
                    drained += out;
                }
                EXPECT_NEAR(c.zs - c.L, pipe.table, .07) << m << " layers, " << dt << " s";
                EXPECT_NEAR(drained, pipe.drained, .11 * pipe.drained)
                    << m << " layers, " << dt << " s";
            }
}

TEST(SigmaMovingColumn, ALongPieceKeepsADrainingTableMoving) {
    // A column ten minutes into a deep loss of 4 mm/h, its lower layers full. Solved in one piece
    // of 300 s, the table once fell by 3 cm where shorter pieces give 14 to 22 cm.
    const soil::Params p = bellingeSoil();
    constexpr double zs = 5., length = 2.286951820901142, dt = 300.;
    const auto fall = [&](int parts) {
        std::vector<double> theta{0.3076581603839476,  0.3481126140471872, 0.3894821349716257,
                                  0.4005161381726577,  0.4069849891329389, 0.4098326704828455,
                                  0.40998897999041534, 0.40997962291510714},
            edge{0.34329327330158893, 0.7447454168440628, 0.810466899286256,  0.8489819235364572,
                 0.8877764462839027,  0.9256885761446667, 0.9583961767680813, 1.0},
            slope{0.9996935704175417,
                  0.9976433574546111,
                  0.9842925306274211,
                  0.899160025288322,
                  0.7532872544385131,
                  0.3623331714537236,
                  0.05,
                  0.05};
        double table = zs - length;
        for (int k = 0; k < parts; ++k) {
            sigma::ColumnStep st;
            st.L_old = zs - table;
            st.dt = dt / parts;
            double deep = 4e-3 / 3600. * table / zs;
            EXPECT_TRUE(sigma::advanceMoving(p, theta.data(), edge.data(), slope.data(), 8, zs, 0.,
                                             deep, st, table));
        }
        return zs - length - table;
    };
    const double once = fall(1), fine = fall(30);
    EXPECT_GT(once, .12);
    EXPECT_NEAR(once, fine, .06);
}

TEST(SigmaMovingColumn, ALittlePipeWaterDoesNotLiftTheTableAcrossAThickLayer) {
    // A column over a manhole that has been draining it and turns round: 0.19 mm come in below
    // in five minutes while a pond infiltrates. The soil above the table needs about that much to
    // fill 5 cm; the table once went up by 0.36 m, as if the rise took no water.
    const soil::Params p = bellingeSoil();
    constexpr double zs = 5., length = 2.2906343431099305, dt = 293.887;
    const auto rise = [&](int parts) {
        std::vector<double> theta{.40992553745186827, .39409100449215478, .37268599542838193,
                                  .35023215514289507, .3117807291496843,  .30282835015056819,
                                  .32186304018929074, .3713692463675054},
            edge{.019652689478410375, .026642986566883336, .030289136507398898, .033950333507314835,
                 .047734736248301275, .12210653772961283,  .4397664607564547,   1.},
            slope{1., 1., 1., 1., 1., .47451289551941417, .90767886330005798, .80537251562635315};
        const auto water = [&](double L) {
            double sum = p.theta_s * (zs - L), above = 0.;
            for (int j = 0; j < 8; ++j)
                sum += theta[j] * (edge[j] - std::exchange(above, edge[j])) * L;
            return sum;
        };
        const double before = water(length);
        double L = length, table = zs - L, in = 0.;
        for (int k = 0; k < parts; ++k) {
            sigma::ColumnStep st;
            st.L_old = L;
            st.dt = dt / parts;
            st.q_in = 1.6736136523303368e-06;
            st.pond = .0078394844498125924;
            st.table_pull = 3.1135119715632352e-07;
            st.table_ref = 2.7109888556783268;
            double deep = 0.;
            EXPECT_TRUE(sigma::advanceMoving(p, theta.data(), edge.data(), slope.data(), 8, zs,
                                             .00018587182955643271 / parts, deep, st, table));
            L = zs - table;
            in += st.external + st.f_top * st.dt;
        }
        EXPECT_NEAR(water(L) - before, in, 1e-9);
        return length - L;
    };
    const double once = rise(1), fine = rise(30);
    EXPECT_GT(once, 0.);
    EXPECT_LT(once, .06);
    EXPECT_NEAR(once, fine, .04);
}

TEST(SigmaLayerTransport, ReusedWorkspaceRetainsFreshPartialOutputsAfterRefusal) {
    LayerTransportScratch scratch;
    const auto same = [](const LayerTransportResult& a, const LayerTransportResult& b) {
        EXPECT_EQ(a.error, b.error);
        for (const auto pair :
             {std::pair{&a.mass, &b.mass}, std::pair{&a.concentration, &b.concentration},
              std::pair{&a.transferred, &b.transferred}}) {
            ASSERT_EQ(pair.first->size(), pair.second->size());
            if (!pair.first->empty())
                EXPECT_EQ(std::memcmp(pair.first->data(), pair.second->data(),
                                      pair.first->size() * sizeof(double)),
                          0);
        }
    };
    for (int n : {1, 65, 8, 2, 1})
        for (bool euler : {false, true})
            for (bool signed_species : {false, true})
                for (int refusal : {0, 1, 2, 3, 0}) {
                    SCOPED_TRACE(n);
                    SCOPED_TRACE(euler);
                    SCOPED_TRACE(signed_species);
                    SCOPED_TRACE(refusal);
                    std::vector<double> capacity(n, 1.), initial(n, -0.), rhs(n, -0.), donor(n, 0.);
                    std::vector<LayerTransportMove> moves;
                    if (refusal == 1)
                        capacity.back() = std::numeric_limits<double>::quiet_NaN();
                    if (refusal == 2)
                        rhs.pop_back();
                    if (refusal == 3)
                        moves.push_back({n - 1, -1, -1.});
                    const auto expected =
                        euler ? advanceLayerTransportEuler(capacity, initial, rhs, moves,
                                                           signed_species, &donor)
                              : solveLayerTransport(capacity, rhs, moves, signed_species);
                    const auto& actual =
                        euler ? advanceLayerTransportEuler(capacity, initial, rhs, moves, scratch,
                                                           signed_species, &donor)
                              : solveLayerTransport(capacity, rhs, moves, scratch, signed_species);
                    same(actual, expected);
                }
}
