// SPDX-License-Identifier: Apache-2.0

/**
 * @file      test_lid_nodes.cpp
 * @brief     Tests for lid nodes.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include "core/SWMMEngine.hpp"
#include "core/InpWriter.hpp"
#include "plugins/DefaultInputPlugin.hpp"
#include "input/PostParseResolver.hpp"
#include "hydrology/LidNode.hpp"
#ifdef OPENSWMM_HAS_2D
#include "2d/heat/LidNodeHeat.hpp"
#include "2d/heat/PorousHeat.hpp"
using namespace openswmm::twoD;
#endif
#include "quality/QualityRouting.hpp"
#include "hydraulics/Node.hpp"
#include "hydraulics/Exfiltration.hpp"
#ifdef OPENSWMM_HAS_2D
#include <openswmm/engine/openswmm_gw2d.h>
#include "2d/subsurface/SubsurfaceSections.hpp"
#include "hydrology/LidNodeAquifer.hpp"
#include "hydrology/LidNodeRichardsState.hpp"
#include "2d/subsurface/LidNodeExchange.hpp"
#include "2d/subsurface/CommonSourceStage.hpp"
#include "2d/solver/InertialEdges.hpp"
#include "2d/data/SurfaceStateData.hpp"
#include "core/CompletedSourceArchive.hpp"
#include "hydraulics/Routing.hpp"
#endif
#ifdef LID_TEST_GEOPACKAGE
#include <sqlite3.h>
#endif
#include "openswmm/engine/openswmm_infrastructure.h"
#include "openswmm/engine/openswmm_links.h"
#include "openswmm/engine/openswmm_pollutants.h"
#include "core/HotStartManager.hpp"
#include "core/UnitConversion.hpp"
#include "input/geopackage/GeoPackageReader.hpp"
#include "input/geopackage/GeoPackageWriter.hpp"
#include "edit/ObjectDeleter.hpp"
#include "edit/TypeConverter.hpp"
#include <filesystem>
#include <fstream>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>
using namespace openswmm;
namespace {
/**
 * @brief Construct the basic storage-LID stack and an outfall for node-layer tests.
 *
 * Stack contains 6 in surface, 12 in media, 6 in aggregate and a bottom layer with native authored
 * coefficients; lid attachment sets bottom elevation10. Does not initialize LID runtime, connect
 * links or run physics.
 * @return Owned uninitialized context with S storage/O outfall, 100 ft2 functional storage and one
 *     NODE stack attached to S.
 */
SimulationContext model() {
    SimulationContext c;
    c.nodes.resize(2);
    c.node_names.add("S");
    c.node_names.add("O");
    c.node_subtypes.set_node_type(c.nodes, 0, NodeType::STORAGE);
    c.node_subtypes.set_node_type(c.nodes, 1, NodeType::OUTFALL);
    c.node_subtypes.storages.c[0] = 100.0;
    c.nodes.full_depth[0] = 2.0;
    c.lid_names.add("Stack");
    c.lid_controls.names = {"Stack"};
    c.lid_controls.lid_type = {"NODE"};
    c.lid_controls.node_layers = {{{LidNodeLayerKind::Surface, {6, 0.1}},
                                   {LidNodeLayerKind::Media, {12, .45, .2, .08, 2, 10, 3}},
                                   {LidNodeLayerKind::Aggregate, {6, .4, 100}},
                                   {LidNodeLayerKind::Bottom, {.5, 0}}}};
    c.node_subtypes.storages.lid[0] = {0, 10};
    return c;
}
}
TEST(LidNodes, ArbitraryOrderedLayersAndValidation) {
    auto c = model();
    auto& stack = c.lid_controls.node_layers[0];
    for (int i = 0; i < 40; ++i)
        stack.insert(stack.end() - 1, {LidNodeLayerKind::Media, {1, .5, .2, .1, 2, 5, 3}});
    EXPECT_EQ(stack.size(), 44u);
    EXPECT_TRUE(lidnode::validateStack(stack).empty());
    EXPECT_DOUBLE_EQ(lidnode::thickness(stack), 64.0);
    lidnode::sync(c, 0);
    EXPECT_NEAR(c.nodes.full_depth[0], 64.0 / 12.0, 1.e-14);
    lidnode::validate(c);
    EXPECT_TRUE(c.errors.empty());
    stack[2].params[1] = 1.1;
    EXPECT_FALSE(lidnode::validateStack(stack).empty());
}
#ifdef OPENSWMM_HAS_2D
TEST(LidNodes, ThermalGraphUsesAcceptedWaterCapacityAndLayerSeriesResistance) {
    LidNodeState state;
    state.cells = {{.5, 1.5, 2, 2, 1, 0, 0, 0, 0, 0, 0, LidNodeLayerKind::Surface, 0},
                   {0, .5, 1, 2, .45, .2, .2, .08, 0, 0, 0, LidNodeLayerKind::Media, 1}};
    ConductionConfig material;
    LidNodeThermalGraph graph;
    constexpr double cpw = 4.184e6, initial = -5;
    ASSERT_TRUE(twoD::buildLidNodeThermalGraph(state, 2, cpw, material, initial, graph).empty());
    ASSERT_EQ(graph.stores.size(), 2u);
    ASSERT_EQ(graph.contacts.size(), 1u);
    const double m3 = .028316846592, m2 = .09290304, metres = .3048;
    const double water_surface = 2 * m3;
    const double bulk_media = 1 * m3, water_media = .2 * m3;
    const double expected_surface = water_surface * cpw;
    const double expected_media = water_media * cpw + (bulk_media - water_media) *
                                                          material.sed_density *
                                                          material.sed_specific_heat;
    EXPECT_NEAR(graph.stores[0].capacity, expected_surface, 1e-9);
    EXPECT_NEAR(graph.stores[1].capacity, expected_media, 1e-9);
    const double lambda_media = .2 * material.water_conductivity + .8 * material.sed_conductivity;
    const double g =
        2 * m2 / (.5 * metres / material.water_conductivity + .25 * metres / lambda_media);
    EXPECT_NEAR(graph.contacts[0].conductance, g, 1e-12);
    EXPECT_NEAR(graph.stores[0].energy / graph.stores[0].capacity, initial, 1e-14);
    EXPECT_NEAR(graph.stores[1].energy / graph.stores[1].capacity, initial, 1e-14);
}
TEST(LidNodes, ThermalContactIsReciprocalAndDryMatrixContinuesConducting) {
    LidNodeState state;
    state.cells = {{.5, 1.5, 2, 2, 1, 0, 0, 0, 0, 0, 0, LidNodeLayerKind::Surface, 0},
                   {0, .5, 1, 2, .45, 0, .2, .08, 0, 0, 0, LidNodeLayerKind::Media, 1},
                   {-.5, 0, 1, 2, .4, 0, 0, 0, 0, 0, 0, LidNodeLayerKind::Aggregate, 2}};
    ConductionConfig material;
    LidNodeThermalGraph graph;
    ASSERT_TRUE(twoD::buildLidNodeThermalGraph(state, 0, 4.184e6, material, -5, graph).empty());
    ASSERT_EQ(graph.stores.size(), 2u);
    ASSERT_EQ(graph.contacts.size(), 1u);
    std::vector<ThermalStore> stores = graph.stores;
    stores.push_back({2e6, 24e6});
    auto contacts = graph.contacts;
    contacts.push_back({2, 1, 150});
    const double before = stores[0].energy + stores[1].energy + stores[2].energy;
    const auto coupled = solveThermalContacts(stores, contacts, {}, 3600);
    ASSERT_TRUE(coupled.error.empty()) << coupled.error;
    EXPECT_GT(coupled.energy[1] - stores[1].energy, 0);
    EXPECT_LT(coupled.energy[2] - stores[2].energy, 0);
    EXPECT_NEAR(std::accumulate(coupled.energy.begin(), coupled.energy.end(), 0.0), before, 1e-7);
    EXPECT_NEAR(coupled.energy[2] - stores[2].energy, -coupled.contact_j.back(), 1e-7);
    EXPECT_NEAR((coupled.energy[0] - stores[0].energy) + (coupled.energy[1] - stores[1].energy),
                coupled.contact_j.back(), 1e-7);

    std::vector<ThermalBoundary> boundary = {{0, 250, 15, 0}};
    const auto dry = solveThermalContacts(graph.stores, graph.contacts, boundary, 3600);
    ASSERT_TRUE(dry.error.empty()) << dry.error;
    EXPECT_GT(dry.temperature[0], graph.stores[0].energy / graph.stores[0].capacity);
    EXPECT_GT(dry.temperature[1], graph.stores[1].energy / graph.stores[1].capacity);
    EXPECT_NEAR(std::accumulate(dry.energy.begin(), dry.energy.end(), 0.0) -
                    std::accumulate(graph.stores.begin(), graph.stores.end(), 0.0,
                                    [](double x, const ThermalStore& s) { return x + s.energy; }),
                dry.boundary_j[0], 1e-7);
}
TEST(LidNodes, BottomGroundContactUsesMappedAreaAndBothHalfLayerResistances) {
    LidNodeState state;
    state.cells = {{.5, 1.5, 2, 2, 1, 0, 0, 0, 0, 0, 0, LidNodeLayerKind::Surface, 0},
                   {0, .5, 1, 2, .45, .2, .2, .08, 0, 0, 0, LidNodeLayerKind::Media, 1}};
    ConductionConfig material;
    LidNodeThermalGraph graph;
    ASSERT_TRUE(twoD::buildLidNodeThermalGraph(state, 2, 4.184e6, material, -5, graph).empty());
    ThermalContact contact{0, 1, 7};
    constexpr double overlap = .1, ground_area = .2, soil_dz = .4, soil_lambda = 1.5,
                     interface_resistance = .02;
    ASSERT_TRUE(twoD::buildLidNodeGroundThermalContact(graph, 3, 2, overlap, ground_area, soil_dz,
                                                       soil_lambda, interface_resistance, contact)
                    .empty());
    const double lambda_lid = .2 * material.water_conductivity + .8 * material.sed_conductivity;
    const double expected = overlap / (.5 * graph.physical_thickness_m.back() / lambda_lid +
                                       interface_resistance + .5 * soil_dz / soil_lambda);
    EXPECT_EQ(contact.a, 1);
    EXPECT_EQ(contact.b, 2);
    EXPECT_NEAR(contact.conductance, expected, 1e-14);

    auto stores = graph.stores;
    stores.push_back({3e6, 45e6});
    auto contacts = graph.contacts;
    contacts.push_back(contact);
    const double before =
        std::accumulate(stores.begin(), stores.end(), 0.,
                        [](double sum, const ThermalStore& store) { return sum + store.energy; });
    const auto solved = solveThermalContacts(stores, contacts, {}, 1800);
    ASSERT_TRUE(solved.error.empty()) << solved.error;
    EXPECT_NEAR(std::accumulate(solved.energy.begin(), solved.energy.end(), 0.), before, 1e-7);
    EXPECT_NEAR(solved.energy[2] - stores[2].energy, solved.contact_j.back(), 1e-7);
    EXPECT_NEAR((solved.energy[0] - stores[0].energy) + (solved.energy[1] - stores[1].energy),
                -solved.contact_j.back(), 1e-7);

    const auto unchanged = contact;
    EXPECT_FALSE(twoD::buildLidNodeGroundThermalContact(graph, 3, 2, .201, ground_area, soil_dz,
                                                        soil_lambda, interface_resistance, contact)
                     .empty());
    EXPECT_EQ(contact.a, unchanged.a);
    EXPECT_EQ(contact.b, unchanged.b);
    EXPECT_DOUBLE_EQ(contact.conductance, unchanged.conductance);
}
TEST(LidNodes, AcceptedWaterReceiptsCarryProducerTemperatureSensibleEnergy) {
    LidNodeState state;
    state.cells = {{.5, 1.5, 2, 2, 1, 0, 0, 0, 0, 0, 0, LidNodeLayerKind::Surface, 0},
                   {0, .5, 1, 2, .45, .2, .2, .08, 0, 0, 0, LidNodeLayerKind::Media, 1}};
    ConductionConfig material;
    LidNodeThermalGraph graph;
    ASSERT_TRUE(twoD::buildLidNodeThermalGraph(state, 2, 4.184e6, material, -5, graph).empty());
    const double before = graph.stores[0].energy + graph.stores[1].energy;
    const double cp = 4.184e6;
    const double internal = .01 * cp * (-5.0); // the surface donor starts at -5 C
    const double after_internal = graph.stores[1].energy + internal;
    const double media_water = graph.physical_water_m3[1] + .01;
    const double media_capacity =
        media_water * cp + (graph.physical_matrix_bulk_m3[1] - media_water) *
                               graph.physical_matrix_capacity_density[1];
    const double media_temperature = after_internal / media_capacity;
    const double external_in = .002 * cp * 10.0;
    const double external_out = .003 * cp * media_temperature;
    const std::vector<LidThermalWaterTransfer> transfers = {
        {0, 1, .01, 0},    // internal LID transfer uses the donor temperature at this packet
        {-1, 0, .002, 10}, // prescribed exterior source uses its producer temperature
        {1, -1, .003, 0}}; // later export uses the updated layer temperature and capacity
    std::vector<double> energy;
    double external = 0;
    ASSERT_TRUE(twoD::transferLidNodeThermalEnergy(graph, state.cells.size(), cp, transfers, energy,
                                                   external)
                    .empty());
    ASSERT_EQ(energy.size(), 2u);
    EXPECT_NEAR(energy[0], graph.stores[0].energy - internal + external_in, 1e-8);
    EXPECT_NEAR(energy[1], after_internal - external_out, 1e-8);
    EXPECT_NEAR(external, external_in - external_out, 1e-8);
    EXPECT_NEAR(std::accumulate(energy.begin(), energy.end(), 0.0), before + external, 1e-8);
}
TEST(LidNodes, InvalidAcceptedThermalTransferLeavesOutputsUntouched) {
    LidNodeState state;
    state.cells = {{0, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, LidNodeLayerKind::Surface, 0}};
    ConductionConfig material;
    LidNodeThermalGraph graph;
    ASSERT_TRUE(twoD::buildLidNodeThermalGraph(state, 1, 4.184e6, material, 2, graph).empty());
    std::vector<double> energy = {17};
    double external = 23;
    const auto error =
        twoD::transferLidNodeThermalEnergy(graph, 1, 4.184e6, {{0, 1, .001, 0}}, energy, external);
    EXPECT_NE(error.find("Invalid accepted LID thermal water transfer"), std::string::npos);
    EXPECT_EQ(energy, (std::vector<double>{17}));
    EXPECT_DOUBLE_EQ(external, 23);
}
TEST(LidNodes, ThermalGraphRefusesUnbookedEnergyWhenSurfaceWaterDisappears) {
    LidNodeState state;
    state.cells = {{.5, 1.5, 2, 2, 1, 0, 0, 0, 0, 0, 0, LidNodeLayerKind::Surface, 0},
                   {0, .5, 1, 2, .45, .2, .2, .08, 0, 0, 0, LidNodeLayerKind::Media, 1}};
    ConductionConfig material;
    LidNodeThermalGraph graph;
    ASSERT_TRUE(twoD::buildLidNodeThermalGraph(state, 2, 4.184e6, material, 4, graph).empty());
    std::vector<double> energy;
    for (const auto& store : graph.stores)
        energy.push_back(store.energy);
    ASSERT_TRUE(twoD::publishLidNodeThermalEnergy(state, graph, energy).empty());
    LidNodeThermalGraph dry;
    EXPECT_NE(twoD::buildLidNodeThermalGraph(state, 0, 4.184e6, material, 4, dry)
                  .find("LID thermal energy remains in a cell with no thermal capacity."),
              std::string::npos);
}
TEST(LidNodes, ThermalGraphRejectsBrokenGeometryWithoutReplacingPublishedGraph) {
    LidNodeState state;
    state.cells = {{.5, 1.5, 2, 2, 1, 0, 0, 0, 0, 0, 0, LidNodeLayerKind::Surface, 0},
                   {-.1, .4, 1, 2, .45, .2, .2, .08, 0, 0, 0, LidNodeLayerKind::Media, 1}};
    ConductionConfig material;
    LidNodeThermalGraph graph;
    graph.cells = {42};
    graph.stores = {{10, 20}};
    const auto error = twoD::buildLidNodeThermalGraph(state, 2, 4.184e6, material, 4, graph);
    EXPECT_NE(error.find("contiguous physical layers"), std::string::npos);
    ASSERT_EQ(graph.cells.size(), 1u);
    EXPECT_EQ(graph.cells[0], 42u);
    ASSERT_EQ(graph.stores.size(), 1u);
    EXPECT_DOUBLE_EQ(graph.stores[0].energy, 20);
}
TEST(LidNodes, ThermalPublicationRejectsUnorderedGraphWithoutChangingState) {
    LidNodeState state;
    state.cells.resize(2);
    state.thermal_energy = {13, 29};
    LidNodeThermalGraph graph;
    graph.cells = {1, 0};
    graph.stores = {{1, 13}, {1, 29}};
    const auto error = twoD::publishLidNodeThermalEnergy(state, graph, {30, 40});
    EXPECT_NE(error.find("duplicated or out of order"), std::string::npos);
    EXPECT_EQ(state.thermal_energy, (std::vector<double>{13, 29}));
}
#endif
TEST(LidNodes, RejectsDepthMismatchAndDuplicateAssignment) {
    auto c = model();
    c.nodes.full_depth[0] = 4;
    lidnode::validate(c);
    ASSERT_EQ(c.errors.size(), 1u);
    EXPECT_NE(c.errors[0].find("MaxDepth"), std::string::npos);
    lidnode::readNodes(c, {"S Stack 10"});
    EXPECT_EQ(c.errors.size(), 2u);
}
TEST(LidNodes, InputRoundTripPreservesRepeatedLayers) {
    auto c = model();
    auto& stack = c.lid_controls.node_layers[0];
    stack.insert(stack.begin() + 2, {LidNodeLayerKind::Media, {12, .4, .25, .1, .75, 8, 5}});
    lidnode::sync(c, 0);
    auto dir =
        std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) / "../../output/lid_nodes_2026_10_04";
    std::filesystem::create_directories(dir);
    const auto path = (dir / "roundtrip.inp").string();
    ASSERT_EQ(inp_writer::writeInpFile(c, path), 0);
    SimulationContext reread;
    DefaultInputPlugin plugin;
    ASSERT_EQ(plugin.read(path, reread), 0);
    input::resolve_cross_references(reread);
    ASSERT_TRUE(reread.errors.empty()) << (reread.errors.empty() ? "" : reread.errors.front());
    ASSERT_EQ(reread.lid_controls.node_layers[0].size(), 5u);
    EXPECT_DOUBLE_EQ(reread.lid_controls.node_layers[0][2].params[4], .75);
    EXPECT_EQ(reread.node_subtypes.storages.lid[0].control, 0);
    EXPECT_DOUBLE_EQ(reread.node_subtypes.storages.lid[0].initial_saturation, 10);
}
TEST(LidNodes, AtomicApiStackAndStorageAssignment) {
    SWMMEngine engine;
    engine.context() = model();
    engine.context().state = EngineState::OPENED;
    auto h = reinterpret_cast<SWMM_Engine>(&engine);
    SWMM_LidNodeLayer rows[] = {{2, {24, .4, 30}}};
    ASSERT_EQ(swmm_lid_node_layers_set(h, 0, rows, 1), 0);
    EXPECT_EQ(swmm_lid_node_layer_count(h, 0), 1);
    EXPECT_DOUBLE_EQ(engine.context().nodes.full_depth[0], 2);
    rows[0].params[1] = 1.2;
    EXPECT_NE(swmm_lid_node_layers_set(h, 0, rows, 1), 0);
    SWMM_LidNodeLayer out{};
    ASSERT_EQ(swmm_lid_node_layer_get(h, 0, 0, &out), 0);
    EXPECT_DOUBLE_EQ(out.params[1], .4);
    EXPECT_NE(swmm_node_set_lid(h, 1, 0, 10), 0);
    EXPECT_EQ(swmm_node_set_lid(h, 0, -1, 0), 0);
    int control;
    double sat;
    EXPECT_EQ(swmm_node_get_lid(h, 0, &control, &sat), 0);
    EXPECT_EQ(control, -1);
}
TEST(LidNodes, RetainedAndMobileStorageConserveWater) {
    auto c = model();
    lidnode::initialize(c);
    const double initial = lidnode::heldVolume(c, 0);
    EXPECT_GT(initial, 0.0);
    const double totalCapacity =
        node::getVolume(c.nodes, 0, 2, &c.tables, 0, &c.node_subtypes) + initial;
    EXPECT_NEAR(totalCapacity, 100 * (.5 * .9 + 1 * .45 + .5 * .4), 1.e-10);
    for (int step = 0; step < 100; ++step) {
        c.nodes.lat_flow[0] = .01;
        lidnode::prepareStep(c, 10.0, 0.0);
        // Closed-bucket hydraulic balance of the uncaptured inflow.
        c.nodes.volume[0] += c.nodes.lat_flow[0] * 10;
        lidnode::finishStep(c);
        EXPECT_NEAR(c.nodes.volume[0] + lidnode::heldVolume(c, 0), initial + .1 * (step + 1),
                    1.e-9);
        for (const auto& cell : c.node_subtypes.storages.lid_state[0].cells) {
            EXPECT_GE(cell.theta, cell.wilting_point - 1.e-14);
            EXPECT_LE(cell.theta, cell.porosity + 1.e-14);
        }
    }
}
TEST(LidNodes, MobileDepthVolumeInverseAcrossEveryLayer) {
    auto c = model();
    lidnode::initialize(c);
    for (double depth : {.1, .49, .5, .55, 1.2, 1.49, 1.5, 1.8, 2.0}) {
        double v = node::getVolume(c.nodes, 0, depth, &c.tables, 0, &c.node_subtypes);
        EXPECT_NEAR(node::getDepth(c.nodes, 0, v, &c.tables, 0, &c.node_subtypes), depth, 1.e-12);
    }
}
namespace {
/**
 * @brief Write the Richards stack deck of soa_richards_lid with an outlet pipe of the given diameter.
 *
 * S is a 100 ft2 storage carrying the NODE stack with Richards flow, 0.05 cfs of dry-weather inflow and
 * one circular conduit D to the outfall O. The pipe stays dry for the whole run: the stack holds the
 * inflow.
 * @param[in] dir Existing output directory.
 * @param[in] stem File stem.
 * @param[in] diameter Pipe diameter in ft.
 * @return Path of the written deck.
 */
std::string writeDryOutletDeck(const std::filesystem::path& dir, const char* stem,
                               double diameter) {
    const auto inp = (dir / (std::string(stem) + ".inp")).string();
    std::ofstream f(inp);
    f << R"([OPTIONS]
FLOW_UNITS CFS
FLOW_ROUTING DYNWAVE
START_DATE 01/01/2004
END_DATE 01/01/2004
END_TIME 00:05:00
ROUTING_STEP 00:00:01
VARIABLE_STEP 0
REPORT_STEP 00:01:00
IGNORE_QUALITY YES
[STORAGE]
S 0 2 0 FUNCTIONAL 0 0 100 0 0
[OUTFALLS]
O 0 FREE NO
[CONDUITS]
D S O 10 .013 .75 0 0 0
[XSECTIONS]
D CIRCULAR )"
      << diameter << R"( 0 0 0
[DWF]
S FLOW .05
[LID_CONTROLS]
Stack NODE
Stack SURFACE 6 .1
Stack MEDIA 12 .45 .2 .08 2 10 3
Stack AGGREGATE 6 .4 100
Stack BOTTOM .5 0
[LID_NODES]
S Stack 10
[LID_RICHARDS]
Stack OPTIONS 4 1e-7 1e-5 30
Stack 2 .03 2 1.6 .5 .0001
Stack 3 .03 2 1.6 .5 .0001
)";
    return inp;
}
}

// Issue #294: the cold start seeded a conduit's opening depth and volume from its end nodes'
// reported depths. A Richards LID node reports the depth of its stack while its port sits in
// unsaturated media, so the first step found the conduit dry and the node's volume equation
// credited the node the phantom opening volume: 4.04 ft3 on a 15 ft3 node for a 2 ft pipe. The
// water a dry outlet pipe's diameter can add to its LID node is nothing.
TEST(LidNodes, DryOutletPipeDiameterDoesNotFeedTheNode) {
    auto dir =
        std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) / "../../output/lid_nodes_2026_12_14";
    std::filesystem::create_directories(dir);
    struct Run {
        double initial; // S mobile + retained water before the first step
        double after;   // the same after one 1 s step
        double ledger;  // routing_init_storage
        double pipe;    // D's volume after one step
    };
    auto run = [&](const char* stem, double diameter, Run& r) {
        const auto inp = writeDryOutletDeck(dir, stem, diameter);
        SWMMEngine e;
        ASSERT_EQ(e.open(inp.c_str(), (dir / (std::string(stem) + ".rpt")).string().c_str(),
                         (dir / (std::string(stem) + ".out")).string().c_str()),
                  0);
        ASSERT_EQ(e.initialize(), 0);
        ASSERT_EQ(e.start(1), 0);
        const auto& c = e.context();
        const int s = c.node_names.find("S");
        const int d = c.link_names.find("D");
        ASSERT_GE(s, 0);
        ASSERT_GE(d, 0);
        r.initial = c.nodes.volume[s] + lidnode::heldVolume(c, s);
        r.ledger = c.mass_balance.routing_init_storage;
        double t = 0;
        ASSERT_EQ(e.step(&t), 0);
        r.after = c.nodes.volume[s] + lidnode::heldVolume(c, s);
        r.pipe = c.links.volume[d];
        e.end();
        e.close();
    };
    Run narrow{}, wide{};
    run("dry_outlet_0p1ft", 0.1, narrow);
    run("dry_outlet_2ft", 2.0, wide);
    ASSERT_GT(narrow.initial, 10.0) << "the stack's initial moisture is the node's water";
    EXPECT_NEAR(narrow.initial, wide.initial, 1e-9);
    // The pipe is dry after the step in both decks.
    EXPECT_LT(narrow.pipe, 1e-3);
    EXPECT_LT(wide.pipe, 1e-3);
    // One second of 0.05 cfs is all the node may gain, whatever the pipe's diameter.
    EXPECT_NEAR(narrow.after - narrow.initial, 0.05, 1e-3) << "narrow pipe";
    EXPECT_NEAR(wide.after - wide.initial, 0.05, 1e-3) << "wide pipe (was +4.09 ft3)";
    // The ledger opens with the node's water and a dry pipe's wetting volume, nothing more.
    EXPECT_NEAR(narrow.ledger, narrow.initial, 1e-3);
    EXPECT_NEAR(wide.ledger, wide.initial, 1e-3) << "was +4.04 ft3 of phantom pipe volume";
}

TEST(LidNodes, RoutedBucketConservation) {
    auto dir =
        std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) / "../../output/lid_nodes_2026_10_04";
    std::filesystem::create_directories(dir);
    const auto inp = (dir / "bucket.inp").string();
    std::ofstream f(inp);
    f << R"([OPTIONS]
FLOW_UNITS CFS
FLOW_ROUTING DYNWAVE
START_DATE 01/01/2004
END_DATE 01/01/2004
END_TIME 00:10:00
ROUTING_STEP 00:00:01
VARIABLE_STEP 0
REPORT_STEP 00:01:00
IGNORE_QUALITY YES
[STORAGE]
S 0 2 0 FUNCTIONAL 0 0 100 0 0
[OUTFALLS]
O 0 FREE NO
[ORIFICES]
D S O BOTTOM 0 0.6 NO 0
[XSECTIONS]
D CIRCULAR .1 0 0 0
[DWF]
S FLOW .01
[LID_CONTROLS]
Stack NODE
Stack SURFACE 6 .1
Stack MEDIA 12 .45 .2 .08 2 10 3
Stack AGGREGATE 6 .4 100
[LID_NODES]
S Stack 10
[LID_NODE_OUTLETS]
D 3 BOTTOM
)";
    f.close();
    SWMMEngine e;
    ASSERT_EQ(e.open(inp.c_str(), (dir / "bucket.rpt").string().c_str(),
                     (dir / "bucket.out").string().c_str()),
              0);
    ASSERT_EQ(e.initialize(), 0);
    ASSERT_EQ(e.start(1), 0);
    double t = 0;
    do {
        ASSERT_EQ(e.step(&t), 0);
    } while (t > 0);
    ASSERT_EQ(e.end(), 0);
    auto& mb = e.context().mass_balance;
    const double initial = mb.routing_init_storage;
    const double final = mb.routing_final_storage;
    const double input = mb.routing_dry_weather + mb.routing_external;
    const double output =
        mb.routing_outflow + mb.routing_flooding + mb.routing_evap_loss + mb.routing_seep_loss;
    EXPECT_NEAR(initial + input, final + output, 0.02)
        << "initial=" << initial << " final=" << final << " input=" << input
        << " output=" << output;
    e.close();
}

TEST(LidNodes, HotstartRetainsMoistureAndCloggingHistory) {
    auto c = model();
    c.pollutant_names.add("TSS");
    c.pollutants.resize_pollutants(1);
    lidnode::initialize(c);
    c.node_subtypes.storages.lid_state[0].quality_mass.assign(
        c.node_subtypes.storages.lid_state[0].cells.size(), 12.5);
    c.nodes.lat_flow[0] = .1;
    lidnode::prepareStep(c, 20, 0);
    lidnode::finishStep(c);
    const auto saved = c.node_subtypes.storages.lid_state[0];
    const auto path = (std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) /
                       "../../output/lid_nodes_2026_10_04/profile.hsf")
                          .string();
    std::unique_ptr<HotStartFile> hs(HotStartManager::save(c, path));
    ASSERT_TRUE(hs);
    EXPECT_EQ(hs->header.version, 10u);
    hs.reset(HotStartManager::open(path));
    ASSERT_TRUE(hs);
    lidnode::initialize(c);
    ASSERT_EQ(HotStartManager::apply(*hs, c), 0);
    const auto& restored = c.node_subtypes.storages.lid_state[0];
    EXPECT_DOUBLE_EQ(restored.held_volume, saved.held_volume);
    EXPECT_DOUBLE_EQ(restored.treated_volume, saved.treated_volume);
    EXPECT_EQ(restored.quality_mass, saved.quality_mass);
    for (std::size_t k = 0; k < saved.cells.size(); ++k)
        EXPECT_DOUBLE_EQ(restored.cells[k].theta, saved.cells[k].theta);
    c.node_subtypes.storages.lid_state[0].cells.pop_back();
    EXPECT_GT(HotStartManager::apply(*hs, c), 0);
}
#ifdef LID_TEST_GEOPACKAGE
TEST(LidNodes, GeoPackagePreservesOrderedLayersAndAssignment) {
    auto c = model();
    c.pollutant_names.add("TSS");
    c.pollutants.resize_pollutants(1);
    c.lid_controls.node_layers[0][1].treatment = {{"TSS", .25, 1.5, "R = 0.2"}};
    // Populate all standard parallel columns as a parsed model would.
    c.lid_controls.surface.resize(1);
    c.lid_controls.soil.resize(1);
    c.lid_controls.storage.resize(1);
    c.lid_controls.pavement.resize(1);
    c.lid_controls.drain.resize(1);
    c.lid_controls.drainmat.resize(1);
    c.lid_controls.removals.resize(1);
    const auto path = (std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) /
                       "../../output/lid_nodes_2026_10_04/profile.gpkg")
                          .string();
    ASSERT_EQ(gpkg::write_to_file(path, c, "lid"), 0);
    SimulationContext restored;
    ASSERT_EQ(gpkg::read_from_file(path, restored, "lid"), 0);
    ASSERT_EQ(restored.lid_controls.node_layers.size(), 1u);
    ASSERT_EQ(restored.lid_controls.node_layers[0].size(), 4u);
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(restored.lid_controls.node_layers[0][i].kind,
                  c.lid_controls.node_layers[0][i].kind);
        EXPECT_EQ(restored.lid_controls.node_layers[0][i].params,
                  c.lid_controls.node_layers[0][i].params);
    }
    EXPECT_DOUBLE_EQ(restored.node_subtypes.storages.lid[0].initial_saturation, 10);
    ASSERT_EQ(restored.lid_controls.node_layers[0][1].treatment.size(), 1u);
    const auto& rule = restored.lid_controls.node_layers[0][1].treatment[0];
    EXPECT_EQ(rule.pollutant, "TSS");
    EXPECT_DOUBLE_EQ(rule.removal, .25);
    EXPECT_DOUBLE_EQ(rule.decay, 1.5);
    EXPECT_EQ(rule.expression, "R = 0.2");
}
#endif
TEST(LidNodes, OrdinaryLinksAreNumericallyUnchanged) {
    auto c = model();
    c.links.resize(1);
    c.links.node1[0] = 0;
    c.links.node2[0] = 1;
    const double q = .123456789123456789;
    EXPECT_DOUBLE_EQ(lidnode::exchangePorts(c, 0, q, .783943), q);
}
TEST(LidNodes, PortsRespectAvailableWaterAndBackflowCapacity) {
    auto c = model();
    lidnode::initialize(c);
    c.links.resize(1);
    c.links.node1[0] = 0;
    c.links.node2[0] = 1;
    c.links.offset1[0] = 1.5;
    c.node_subtypes.storages.lid_state[0].cells[0].theta = .1;
    lidnode::resetPorts(c);
    const double q = lidnode::exchangePorts(c, 0, 100, 10);
    EXPECT_NEAR(q, .5, 1.e-12);
    EXPECT_NEAR(lidnode::exchangePorts(c, 0, 100, 10), 0, 1.e-14);
    lidnode::resetPorts(c);
    EXPECT_DOUBLE_EQ(lidnode::exchangePorts(c, 0, -100, 10), -100);
    EXPECT_NEAR(c.node_subtypes.storages.lid_state[0].port_delta[0], 40, 1.e-12);
}

TEST(LidNodes, PartlySubmergedAggregateStillDrainsRetainedWater) {
    auto c = model();
    lidnode::initialize(c);
    auto& state = c.node_subtypes.storages.lid_state[0];
    auto& gravel = state.cells.back();
    gravel.theta = .30;
    state.held_volume = 0;
    for (const auto& cell : state.cells)
        state.held_volume += cell.theta * cell.geometric_volume;
    c.nodes.depth[0] = .01;
    c.nodes.volume[0] = node::getVolume(c.nodes, 0, .01, &c.tables, 0, &c.node_subtypes);
    const double total = state.held_volume + c.nodes.volume[0];
    const double expected = gravel.conductivity * gravel.area * .1;
    lidnode::prepareStep(c, .1, 0);
    EXPECT_NEAR(gravel.theta, .30 - expected / gravel.geometric_volume, 1.e-12);
    EXPECT_NEAR(state.held_volume + c.nodes.volume[0], total, 1.e-12);
}

TEST(LidNodes, ElevatedInletInConnectedCellCannotFillRetainedStoreToPorosity) {
    for (double sign : {-1., 1.}) {
        auto c = model();
        lidnode::initialize(c);
        c.links.resize(1);
        c.links.node1[0] = sign < 0 ? 0 : 1;
        c.links.node2[0] = sign < 0 ? 1 : 0;
        (sign < 0 ? c.links.offset1[0] : c.links.offset2[0]) = .25;
        auto& state = c.node_subtypes.storages.lid_state[0];
        const auto gravel_index = state.cells.size() - 1;
        // The port is above a tiny water table, but its cell is connected to it.
        c.nodes.depth[0] = .01;
        c.nodes.volume[0] = node::getVolume(c.nodes, 0, .01, &c.tables, 0, &c.node_subtypes);
        const double initial_total = c.nodes.volume[0] + state.held_volume;
        const double initial_theta = state.cells.back().theta;
        double previous_depth = c.nodes.depth[0];
        for (int step = 0; step < 100; ++step) {
            lidnode::prepareStep(c, 1, 0);
            lidnode::resetPorts(c);
            c.nodes.inflow[0] = c.nodes.outflow[0] = 0;
            // Hydraulic trials must not consume pore capacity repeatedly.
            for (int trial = 0; trial < 2; ++trial) {
                lidnode::resetPorts(c);
                c.nodes.outflow[0] = 0;
                ASSERT_DOUBLE_EQ(lidnode::exchangePorts(c, 0, sign * .1, 1), sign * .1);
                EXPECT_DOUBLE_EQ(state.port_delta[gravel_index], 0);
            }
            c.nodes.volume[0] += .1 - c.nodes.outflow[0];
            lidnode::finishStep(c);
            EXPECT_LE(state.cells.back().theta, initial_theta);
            EXPECT_NEAR(c.nodes.volume[0] + state.held_volume, initial_total + .1 * (step + 1),
                        1.e-10);
            EXPECT_LT(std::abs(c.nodes.depth[0] - previous_depth), .03);
            previous_depth = c.nodes.depth[0];
        }
    }
}

TEST(LidNodes, ChainedFreeOutletAndBackwaterHaveContinuousStorageHead) {
    const auto dir = std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) / "../../output/lid_partition";
    std::filesystem::create_directories(dir);
    for (const auto* name : {"lid_partition_free", "lid_partition_backwater"}) {
        SWMMEngine e;
        const auto input =
            std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) / "data" / (std::string(name) + ".inp");
        ASSERT_EQ(e.open(input.string().c_str(),
                         (dir / (std::string(name) + ".rpt")).string().c_str(), nullptr),
                  0);
        ASSERT_EQ(e.initialize(), 0);
        ASSERT_EQ(e.start(0), 0);
        double elapsed = 0, previous_depth = e.context().nodes.depth[1];
        double largest_jump = 0, jump_hour = 0;
        do {
            ASSERT_EQ(e.step(&elapsed), 0);
            const double depth = e.context().nodes.depth[1];
            const double change = std::abs(depth - previous_depth);
            if (change > largest_jump) {
                largest_jump = change;
                jump_hour = elapsed * 24;
            }
            previous_depth = depth;
        } while (elapsed > 0);
        ASSERT_EQ(e.end(), 0);
        // This slow-ramped, 1000-ft2 fixture has no rapid hydraulic forcing.
        // Before the fix it conserves water yet raises B by about one foot
        // when retained gravel water collapses into the mobile store.
        EXPECT_LT(largest_jump, .01) << name << " at hour " << jump_hour;
        const auto& balance = e.context().mass_balance;
        for (int p = 0; p < 2; ++p) {
            const double input_mass = balance.qual_routing_init[p] + balance.qual_routing_ex_in[p];
            const double output_mass =
                balance.qual_routing_final[p] + balance.qual_routing_outflow[p] +
                balance.qual_routing_flood[p] + balance.qual_routing_reacted[p] +
                balance.qual_routing_seep[p];
            EXPECT_NEAR(input_mass, output_mass, input_mass * .001) << name;
        }
        e.close();
    }
}

TEST(LidNodes, ElevatedPortsConserveAcrossPondingAndSurcharge) {
    const auto dir =
        std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) / "../../output/lid_nodes_2026_10_04";
    for (const bool reverse : {false, true})
        for (const bool conduit : {false, true}) {
            const auto stem =
                (dir / (std::string(reverse ? "backflow" : "overflow") + (conduit ? "_pipe" : "")))
                    .string();
            std::ofstream f(stem + ".inp");
            f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2004\nEND_DATE 01/01/2004\nEND_TIME 00:05:00\nROUTING_STEP 00:00:01\nVARIABLE_STEP 0\nREPORT_STEP 00:01:00\nIGNORE_QUALITY YES\n"
              << "[STORAGE]\nS 0 2 0 FUNCTIONAL 0 0 100 0 0\n[OUTFALLS]\nO 0 "
              << (reverse ? "FIXED 2.5" : "FREE") << " NO\n"
              << (conduit ? "[CONDUITS]\nD S O 10 .013 1.5 0 0 0\n"
                          : "[ORIFICES]\nD S O SIDE 1.5 0.6 NO 0\n")
              << "[XSECTIONS]\nD CIRCULAR .2 0 0 0\n[DWF]\nS FLOW " << (reverse ? 0.0 : 1.0)
              << "\n[LID_CONTROLS]\nStack NODE\nStack SURFACE 6 .1\nStack MEDIA 12 .45 .2 .08 .01 10 3\nStack AGGREGATE 6 .4 100\n[LID_NODES]\nS Stack 10\n";
            f.close();
            SWMMEngine e;
            ASSERT_EQ(
                e.open((stem + ".inp").c_str(), (stem + ".rpt").c_str(), (stem + ".out").c_str()),
                0);
            ASSERT_EQ(e.initialize(), 0);
            ASSERT_EQ(e.start(1), 0);
            double t = 0;
            do {
                ASSERT_EQ(e.step(&t), 0);
            } while (t > 0);
            ASSERT_EQ(e.end(), 0);
            const auto& mb = e.context().mass_balance;
            EXPECT_NEAR(mb.routing_init_storage + mb.routing_dry_weather + mb.routing_external,
                        mb.routing_final_storage + mb.routing_outflow + mb.routing_flooding +
                            mb.routing_evap_loss + mb.routing_seep_loss,
                        .1)
                << stem;
            for (const auto& c : e.context().node_subtypes.storages.lid_state[0].cells) {
                EXPECT_LE(c.theta, c.porosity + 1.e-12);
                EXPECT_GE(c.theta, c.wilting_point - 1.e-12);
            }
            e.close();
        }
}

TEST(LidNodes, FullySaturatedInitialProfileHasConnectedWaterTable) {
    auto c = model();
    c.node_subtypes.storages.lid[0].initial_saturation = 100;
    lidnode::initialize(c);
    EXPECT_NEAR(lidnode::heldVolume(c, 0) + c.nodes.volume[0], 65, 1.e-12);
    EXPECT_GT(c.nodes.volume[0], 0);
    EXPECT_NEAR(node::getDepth(c.nodes, 0, c.nodes.volume[0], &c.tables, 0, &c.node_subtypes), 1.5,
                1.e-12);
}

TEST(LidNodes, ConvertingStorageClearsOutletAnchors) {
    auto c = model();
    c.links.resize(1);
    c.links.node1[0] = 0;
    c.links.node2[0] = 1;
    c.lid_node_outlets.push_back({0, 3, false});
    edit::convert_node(c, 0, NodeType::JUNCTION);
    EXPECT_TRUE(c.lid_node_outlets.empty());
    EXPECT_EQ(c.node_subtypes.storage_row(0), -1);
}

TEST(LidNodes, UndoingAddedOutletClearsItsAnchor) {
    SWMMEngine engine;
    engine.context() = model();
    engine.context().state = EngineState::OPENED;
    const auto h = reinterpret_cast<SWMM_Engine>(&engine);
    ASSERT_EQ(swmm_link_add(h, "Drain", SWMM_LINK_ORIFICE), 0);
    ASSERT_EQ(swmm_link_set_nodes(h, 0, 0, 1), 0);
    ASSERT_EQ(swmm_lid_node_outlet_set(h, 0, 3, 0), 0);
    ASSERT_EQ(swmm_link_pop_last(h, "Drain"), 0);
    EXPECT_TRUE(engine.context().lid_node_outlets.empty());
}

TEST(LidNodes, SurchargeWetsMediaToFieldCapacityConservatively) {
    auto c = model();
    lidnode::initialize(c);
    c.nodes.depth[0] = 1.5;
    c.nodes.volume[0] = node::getVolume(c.nodes, 0, 1.5, &c.tables, 0, &c.node_subtypes);
    const double before = c.nodes.volume[0] + lidnode::heldVolume(c, 0);
    lidnode::prepareStep(c, 1, 0);
    EXPECT_NEAR(c.nodes.volume[0] + lidnode::heldVolume(c, 0), before, 1.e-12);
    for (const auto& cell : c.node_subtypes.storages.lid_state[0].cells)
        if (cell.kind == LidNodeLayerKind::Media)
            EXPECT_DOUBLE_EQ(cell.theta, cell.field_capacity);
}

TEST(LidNodes, LayerTreatmentApiIsAtomicAndPreservedByPhysicalEdits) {
    SWMMEngine e;
    e.context() = model();
    auto& c = e.context();
    c.state = EngineState::OPENED;
    c.pollutant_names.add("TSS");
    c.pollutants.resize_pollutants(1);
    const auto h = reinterpret_cast<SWMM_Engine>(&e);
    SWMM_LidNodeLayer rows[] = {{1, {12, .45, .2, .08, 2, 10, 3}}, {2, {12, .4, 100}}};
    SWMM_LidLayerTreatment rule{1, 0, 25, 1.5, "R = 0.2"};
    ASSERT_EQ(swmm_lid_node_configure(h, 0, rows, 2, &rule, 1), SWMM_OK);
    ASSERT_EQ(swmm_lid_node_treatment_count(h, 0), 1);
    rows[0].params[0] = 18;
    ASSERT_EQ(swmm_lid_node_layers_set(h, 0, rows, 2), SWMM_OK);
    SWMM_LidLayerTreatment got{};
    ASSERT_EQ(swmm_lid_node_treatment_get(h, 0, 0, &got), SWMM_OK);
    EXPECT_DOUBLE_EQ(got.decay_per_day, 1.5);
    EXPECT_STREQ(got.expression, "R = 0.2");
    rule.removal_percent = 101;
    EXPECT_NE(swmm_lid_node_configure(h, 0, rows, 2, &rule, 1), SWMM_OK);
    ASSERT_EQ(swmm_lid_node_treatment_get(h, 0, 0, &got), SWMM_OK);
    EXPECT_DOUBLE_EQ(got.removal_percent, 25);
    rule.removal_percent = 25;
    rule.expression = "R = nonsense(";
    EXPECT_NE(swmm_lid_node_configure(h, 0, rows, 2, &rule, 1), SWMM_OK);
}
TEST(LidNodes, LayerRatesExpressionsAndTransfersConservePollutantMass) {
    auto c = model();
    c.pollutant_names.add("TSS");
    c.pollutants.resize_pollutants(1);
    c.nodes.conc_old.assign(2, 10);
    c.nodes.conc.assign(2, 10);
    c.nodes.qual_mass_in.assign(2, 0);
    c.nodes.qual_vol_in.assign(2, 0);
    c.mass_balance.qual_routing_reacted.assign(1, 0);
    lidnode::initialize(c);
    auto& state = c.node_subtypes.storages.lid_state[0];
    for (auto& cell : state.cells)
        cell.theta = .1;
    state.quality_old_water.clear();
    for (const auto& cell : state.cells)
        state.quality_old_water.push_back(cell.theta * cell.geometric_volume);
    state.quality_old_mobile = 0;
    c.nodes.old_volume[0] = 0;
    // One transfer across a layer boundary; fixed removal and expression compose.
    state.quality_transfers = {{0, 1, 1}};
    c.lid_controls.node_layers[0][0].treatment = {{"TSS", .25, 0, "R = 0.2"}};
    c.lid_controls.node_layers[0][1].treatment = {{"TSS", 0, 86400 * std::log(2.0), ""}};
    const double before =
        10 * std::accumulate(state.quality_old_water.begin(), state.quality_old_water.end(), 0.0);
    lidnode::prepareQuality(c, 1);
    const double after = std::accumulate(state.quality_mass.begin(), state.quality_mass.end(), 0.0);
    EXPECT_NEAR(before, after + c.mass_balance.qual_routing_reacted[0], 1.e-10);
    // First media cell starts at 20 mass, receives 6, then halves in one second.
    EXPECT_NEAR(state.quality_mass[1], 13, 1.e-10);
    EXPECT_NEAR(state.quality_mass[0], 40, 1.e-10);
}
TEST(LidNodes, LayerTreatmentInputRoundTrip) {
    auto c = model();
    c.pollutant_names.add("TSS");
    c.pollutants.resize_pollutants(1);
    c.lid_controls.node_layers[0][1].treatment = {{"TSS", .25, 1.5, "R = 0.2"}};
    const auto path = (std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) /
                       "../../output/lid_nodes_2026_10_04/treatment_roundtrip.inp")
                          .string();
    ASSERT_EQ(inp_writer::writeInpFile(c, path), 0);
    SimulationContext read;
    DefaultInputPlugin plugin;
    ASSERT_EQ(plugin.read(path, read), 0);
    input::resolve_cross_references(read);
    ASSERT_TRUE(read.errors.empty()) << (read.errors.empty() ? "" : read.errors[0]);
    const auto& rules = read.lid_controls.node_layers[0][1].treatment;
    ASSERT_EQ(rules.size(), 1u);
    EXPECT_DOUBLE_EQ(rules[0].removal, .25);
    EXPECT_EQ(rules[0].expression, "R = 0.2");
}

TEST(LidNodes, RoutedLayerTreatmentMassBalance) {
    const auto dir =
        std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) / "../../output/lid_nodes_2026_10_04";
    for (double inflow : {.01, 1.0})
        for (bool treatment : {false, true}) {
            const auto stem =
                "quality_" + std::to_string(inflow) + (treatment ? "_treated" : "_plain");
            const auto path = (dir / (stem + ".inp")).string();
            std::ofstream f(path);
            f << R"([OPTIONS]
FLOW_UNITS CFS
FLOW_ROUTING DYNWAVE
START_DATE 01/01/2004
END_DATE 01/01/2004
END_TIME 00:05:00
ROUTING_STEP 0.1
VARIABLE_STEP 0
REPORT_STEP 00:01:00
[STORAGE]
S 0 2 0 FUNCTIONAL 0 0 100 0 0
[OUTFALLS]
O 0 FREE NO
[ORIFICES]
D S O SIDE 1.5 .6 NO 0
[XSECTIONS]
D CIRCULAR .2 0 0 0
[POLLUTANTS]
TSS MG/L 0 0 0 0 NO * 0 0 0
[DWF]
S TSS 10
S FLOW )" << inflow
              << R"(
[LID_CONTROLS]
Stack NODE
Stack SURFACE 6 .1
Stack MEDIA 12 .45 .2 .08 2 10 3
Stack AGGREGATE 6 .4 100
[LID_NODES]
S Stack 10
[LID_NODE_OUTLETS]
D 1 BOTTOM
)";
            if (treatment)
                f << "[LID_LAYER_TREATMENT]\nStack 1 TSS 25 1 R = 0.2\nStack 2 TSS 10 2 C = C * 0.9\n";
            f.close();
            SWMMEngine e;
            ASSERT_EQ(e.open(path.c_str(), (dir / (stem + ".rpt")).string().c_str(),
                             (dir / (stem + ".out")).string().c_str()),
                      0);
            ASSERT_EQ(e.initialize(), 0);
            ASSERT_EQ(e.start(1), 0);
            double t = 0;
            do {
                ASSERT_EQ(e.step(&t), 0);
            } while (t > 0);
            ASSERT_EQ(e.end(), 0);
            const auto& b = e.context().mass_balance;
            const double input =
                b.qual_routing_init[0] + b.qual_routing_dw_in[0] + b.qual_routing_ex_in[0];
            const double output = b.qual_routing_final[0] + b.qual_routing_outflow[0] +
                                  b.qual_routing_flood[0] + b.qual_routing_reacted[0] +
                                  b.qual_routing_seep[0] + b.qual_routing_final_dry[0];
            EXPECT_NEAR(input, output, std::max(.001, input * .005))
                << stem << " stored=" << b.qual_routing_final[0]
                << " out=" << b.qual_routing_outflow[0] << " reacted=" << b.qual_routing_reacted[0];
            if (treatment)
                EXPECT_GT(b.qual_routing_reacted[0], 0);
            e.close();
        }
}

TEST(LidNodes, SaturatedAggregateDecayConservesMass) {
    auto c = model();
    c.pollutant_names.add("TSS");
    c.pollutants.resize_pollutants(1);
    c.lid_controls.node_layers[0] = {
        {LidNodeLayerKind::Aggregate, {24, .4, 100}, {{"TSS", 0, 86400 * std::log(2.0), ""}}}};
    c.node_subtypes.storages.lid[0].initial_saturation = 100;
    c.nodes.conc_old.assign(2, 10);
    c.nodes.conc.assign(2, 10);
    c.nodes.qual_mass_in.assign(2, 0);
    c.nodes.qual_vol_in.assign(2, 0);
    c.mass_balance.qual_routing_reacted.assign(1, 0);
    lidnode::initialize(c);
    auto& state = c.node_subtypes.storages.lid_state[0];
    state.quality_old_water.assign(state.cells.size(), 0);
    state.quality_old_mobile = 80;
    c.nodes.old_volume[0] = 80;
    c.nodes.old_depth[0] = 2;
    lidnode::prepareQuality(c, 1);
    EXPECT_NEAR(c.nodes.conc_old[0], 5, 1.e-10);
    EXPECT_NEAR(c.mass_balance.qual_routing_reacted[0], 400, 1.e-10);
}

TEST(LidNodes, PollutantRenameAndDeleteFollowLayerTreatment) {
    SWMMEngine e;
    e.context() = model();
    auto& c = e.context();
    c.state = EngineState::OPENED;
    c.pollutant_names.add("TSS");
    c.pollutant_names.add("BOD");
    c.pollutants.resize_pollutants(2);
    auto& rules = c.lid_controls.node_layers[0][1].treatment;
    rules = {{"TSS", 0, 1, "C = C_TSS * 0.5"}, {"BOD", 0, 0, "R = R_TSS"}};
    ASSERT_EQ(swmm_pollutant_rename(reinterpret_cast<SWMM_Engine>(&e), 0, "Solids"), SWMM_OK);
    EXPECT_EQ(rules[0].pollutant, "Solids");
    EXPECT_EQ(rules[0].expression, "C = C_Solids * 0.5");
    EXPECT_EQ(rules[1].expression, "R = R_Solids");
    edit::delete_pollutant(c, 0);
    EXPECT_TRUE(rules.empty());
}

TEST(LidNodes, ChainedDrainageAndBackflowConservePollutantMass) {
    const auto dir =
        std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) / "../../output/lid_nodes_2026_10_04";
    std::filesystem::create_directories(dir);
    std::ifstream fixture(std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) /
                          "data/lid_chain_mass_balance.inp");
    // OPENSWMM_TEST_SOURCE_DIR is the engine test directory.
    ASSERT_TRUE(fixture.good());
    const std::string base((std::istreambuf_iterator<char>(fixture)), {});
    for (bool media : {false, true})
        for (bool backwater : {false, true})
            for (bool clean_boundary : {false, true}) {
                auto deck = base;
                if (clean_boundary)
                    deck.insert(deck.find("FLOW_UNITS"), "OUTFALL_BACKFLOW_QUALITY ZERO\n");
                if (media) {
                    const auto at = deck.find("Train AGGREGATE 12 .45 100");
                    ASSERT_NE(at, std::string::npos);
                    deck.replace(at, std::string("Train AGGREGATE 12 .45 100").size(),
                                 "Train MEDIA 12 .45 .20 .08 1 10 3");
                }
                if (!backwater) {
                    auto at = deck.find("1.60");
                    while (at != std::string::npos) {
                        deck.replace(at, 4, "0.00");
                        at = deck.find("1.60", at + 4);
                    }
                }
                const auto stem = std::string("chain_") + (media ? "media" : "aggregate") +
                                  (backwater ? "_backwater" : "_free") +
                                  (clean_boundary ? "_zero" : "_last");
                const auto inp = dir / (stem + ".inp");
                std::ofstream(inp) << deck;
                SWMMEngine e;
                ASSERT_EQ(
                    e.open(inp.string().c_str(), (dir / (stem + ".rpt")).string().c_str(), nullptr),
                    0);
                ASSERT_EQ(e.initialize(), 0);
                ASSERT_EQ(e.start(0), 0);
                double t = 0;
                double max_relative_error = 0, max_time = 0;
                double reverse_volume = 0;
                do {
                    ASSERT_EQ(e.step(&t), 0);
                    const auto& c = e.context();
                    const auto& b = c.mass_balance;
                    double stored = 0;
                    for (int n = 0; n < c.n_nodes(); ++n)
                        stored += c.nodes.conc[n * 2 + 1] * c.nodes.volume[n] +
                                  lidnode::heldMass(c, n, 1);
                    for (int j = 0; j < c.n_links(); ++j)
                        stored += c.links.conc[j * 2 + 1] * c.links.volume[j];
                    const double input = b.qual_routing_init[1] + b.qual_routing_ex_in[1];
                    const double output = stored + b.qual_routing_outflow[1] +
                                          b.qual_routing_flood[1] + b.qual_routing_reacted[1] +
                                          b.qual_routing_seep[1] + b.qual_routing_final_dry[1];
                    if (input > 1) {
                        const double error = std::abs(input - output) / input;
                        if (error > max_relative_error) {
                            max_relative_error = error;
                            max_time = t * 24;
                        }
                    }
                    reverse_volume += std::max(0.0, -c.links.flow[1]) * .5;
                } while (t > 0);
                ASSERT_EQ(e.end(), 0);
                for (const auto& warning : e.context().warnings)
                    EXPECT_EQ(warning.find("quality mixtures did not converge"), std::string::npos)
                        << warning;
                const auto& b = e.context().mass_balance;
                for (int p = 0; p < 2; ++p) {
                    const double input = b.qual_routing_init[p] + b.qual_routing_ex_in[p];
                    const double output = b.qual_routing_final[p] + b.qual_routing_outflow[p] +
                                          b.qual_routing_flood[p] + b.qual_routing_reacted[p] +
                                          b.qual_routing_seep[p];
                    EXPECT_NEAR(input, output, input * .001)
                        << stem << " pollutant=" << p << " input=" << input << " output=" << output;
                }
                EXPECT_LT(max_relative_error, .001)
                    << stem << " maximum tracer error at hour " << max_time;
                if (backwater)
                    EXPECT_GT(reverse_volume, 10) << stem;
                e.close();
            }
}

TEST(LidNodes, PercolationCanDrainBelowOneLitreWithoutLosingItsLoad) {
    auto c = model();
    c.pollutant_names.add("Tracer");
    c.pollutants.resize_pollutants(1);
    c.nodes.resize_quality(1);
    c.nodes.conc.assign(2, 10);
    c.nodes.conc_old.assign(2, 10);
    c.mass_balance.resize_quality(1);
    lidnode::initialize(c);
    auto& state = c.node_subtypes.storages.lid_state[0];
    for (const auto& cell : state.cells)
        state.quality_old_water.push_back(cell.theta * cell.geometric_volume);
    const double before = 10 * state.held_volume;
    state.quality_old_mobile = 0;
    // A tiny accepted media-to-mobile transfer drains entirely this step.
    state.quality_transfers = {{5, -1, .002}};
    c.nodes.old_volume[0] = .002;
    c.nodes.volume[0] = 0;
    c.link_names.add("Drain");
    c.links.resize(1);
    c.links.resize_quality(1);
    c.links.type[0] = LinkType::ORIFICE;
    c.links.node1[0] = 0;
    c.links.node2[0] = 1;
    c.links.flow[0] = .004;
    c.nodes.inflow[1] = .004;
    c.nodes.outflow[0] = .004;
    quality::QualitySolver solver;
    solver.init(2, 1, 1);
    solver.execute(c, .5);
    const double exported = .004 * .5 * c.nodes.conc[1];
    EXPECT_NEAR(exported, .02, 1.e-12);
    EXPECT_NEAR(before, lidnode::heldMass(c, 0, 0) + exported, 1.e-10);
}

TEST(LidNodes, WeirAnchorUsesItsPhysicalCrestAndTracksStackEdits) {
    auto c = model();
    c.link_names.add("Spill");
    c.links.resize(1);
    c.links.node1[0] = 0;
    c.links.node2[0] = 1;
    c.link_subtypes.set_link_type(c.links, 0, LinkType::WEIR);
    const int wr = c.link_subtypes.weir_row(0);
    c.nodes.invert_elev[0] = 10;
    c.nodes.invert_elev[1] = 9;
    c.link_subtypes.weirs.crest_height[wr] = 1.5;
    c.lid_node_outlets.push_back({0, 1, false});
    lidnode::validate(c);
    EXPECT_TRUE(c.warnings.empty());
    EXPECT_DOUBLE_EQ(lidnode::portOffset(c, 0, 0), 1.5);
    EXPECT_DOUBLE_EQ(lidnode::portOffset(c, 0, 1), 2.5);
    c.lid_controls.node_layers[0][1].params[0] = 18;
    lidnode::sync(c, 0);
    EXPECT_DOUBLE_EQ(c.link_subtypes.weirs.crest_height[wr], 2);
    EXPECT_DOUBLE_EQ(lidnode::portOffset(c, 0, 0), 2);
}

TEST(LidNodes, PondedWeirAtNonzeroInvertDrawsSurfaceWater) {
    auto c = model();
    c.lid_controls.node_layers[0][2].params[0] = 12;
    lidnode::sync(c, 0);
    c.nodes.invert_elev[0] = .3;
    c.link_names.add("Spill");
    c.links.resize(1);
    c.links.node1[0] = 0;
    c.links.node2[0] = 1;
    c.link_subtypes.set_link_type(c.links, 0, LinkType::WEIR);
    c.link_subtypes.weirs.crest_height[c.link_subtypes.weir_row(0)] = 2;
    lidnode::initialize(c);
    auto& state = c.node_subtypes.storages.lid_state[0];
    state.cells.front().theta = .36; // 0.20 ft of surface ponding above the crest.
    c.nodes.depth[0] = .5;           // Mobile water table remains in the aggregate.
    const double offset = lidnode::portOffset(c, 0, 0);
    EXPECT_NEAR(lidnode::portDepth(c, 0, offset), 2.2, 1.e-12);
    lidnode::resetPorts(c);
    EXPECT_NEAR(lidnode::exchangePorts(c, 0, .1, 1), .1, 1.e-12);
    EXPECT_NEAR(state.port_delta.front(), -.1, 1.e-12);
    for (std::size_t i = 1; i < state.port_delta.size(); ++i)
        EXPECT_EQ(state.port_delta[i], 0);
}

TEST(LidNodes, PortInterfacesAllowRoundoffButPreservePhysicalOffsets) {
    auto c = model();
    lidnode::initialize(c);
    const auto& state = c.node_subtypes.storages.lid_state[0];
    for (std::size_t i = 0; i + 1 < state.cells.size(); ++i) {
        const double boundary = state.cells[i].bottom;
        EXPECT_EQ(lidnode::portCell(state, boundary), i);
        EXPECT_EQ(lidnode::portCell(state, std::nextafter(boundary, 0.0)), i);
        EXPECT_EQ(lidnode::portCell(
                      state, std::nextafter(boundary, std::numeric_limits<double>::infinity())),
                  i);
        EXPECT_EQ(lidnode::portCell(state, boundary - 1.e-8), i + 1);
    }
}

TEST(LidNodes, MobileOutletTreatmentUsesTheSameInterfaceOwnerAsHydraulics) {
    auto c = model();
    c.pollutant_names.add("Tracer");
    c.pollutants.resize_pollutants(1);
    c.nodes.resize_quality(1);
    c.nodes.conc.assign(2, 10);
    c.nodes.conc_old.assign(2, 10);
    c.mass_balance.resize_quality(1);
    // A port exactly at the media/aggregate interface belongs to MEDIA.
    c.lid_controls.node_layers[0][1].treatment = {{"Tracer", .25, 0, {}}};
    c.lid_controls.node_layers[0][2].treatment = {{"Tracer", .75, 0, {}}};
    c.link_names.add("Drain");
    c.links.resize(1);
    c.links.resize_quality(1);
    c.links.node1[0] = 0;
    c.links.node2[0] = 1;
    c.links.flow[0] = .1;
    lidnode::initialize(c);
    for (double offset : {.5, std::nextafter(.5, 0.0), std::nextafter(.5, 1.0)}) {
        c.links.offset1[0] = offset;
        c.node_subtypes.storages.lid_state[0].quality_outlet_conc.assign(
            1, std::numeric_limits<double>::quiet_NaN());
        lidnode::prepareOutletQuality(c, 1, false);
        EXPECT_NEAR(lidnode::outletQuality(c, 0, 0, 0, 10), 7.5, 1.e-12);
    }
    c.links.offset1[0] = .5 - 1.e-8;
    lidnode::prepareOutletQuality(c, 1, false);
    EXPECT_NEAR(lidnode::outletQuality(c, 0, 0, 0, 10), 2.5, 1.e-12);
}

namespace {
/**
 * @brief Sum logged quality-transfer water for one ordered internal layer pair.
 *
 * Does not combine reversed pairs, normalize signs or alter records.
 *
 * @param[in] state Stable LID state with quality_transfers in internal ft3.
 * @param[in] from Exact source layer/cell identifier to match; no index dereference occurs.
 * @param[in] to Exact destination identifier to match.
 * @return Sum of matching transfer volumes in ft3, zero when none match.
 */
double internalTransfer(const LidNodeState& state, int from, int to) {
    double v = 0;
    for (const auto& transfer : state.quality_transfers)
        if (transfer.from == from && transfer.to == to)
            v += transfer.volume;
    return v;
}
/**
 * @brief Apply a closed single-storage test step including retained lateral inflow.
 *
 * Calls prepareStep at time argument zero, adds the resulting c.nodes.lat_flow[0]*dt to node
 * volume, then finishStep. Preparation may change the exposed lateral flow; helper does not
 * independently route links, advance context time or validate a balance.
 *
 * @param[in,out] c Initialized basic fixture with node-zero mobile water storage and valid attached
 *     LID runtime.
 * @param[in] dt Positive timestep in seconds.
 * @param[in] inflow Node-zero lateral inflow in internal CFS, assigned before preparation.
 */
void closedWetStep(SimulationContext& c, double dt, double inflow) {
    c.nodes.lat_flow[0] = inflow;
    lidnode::prepareStep(c, dt, 0);
    c.nodes.volume[0] += c.nodes.lat_flow[0] * dt;
    lidnode::finishStep(c);
}
}
TEST(LidNodes, MediaDrainageUsesLegacyConductivitySlope) {
    for (double slope : {0.0, 10.0, 30.0}) {
        auto c = model();
        c.lid_controls.node_layers[0][1].params[5] = slope;
        EXPECT_TRUE(lidnode::validateStack(c.lid_controls.node_layers[0]).empty());
        lidnode::initialize(c);
        auto& state = c.node_subtypes.storages.lid_state[0];
        for (auto& cell : state.cells)
            if (cell.kind == LidNodeLayerKind::Media)
                cell.theta = .3;
        const double expected = 2.0 / 43200 * std::exp(-slope * (.45 - .3)) * 100 * .1;
        lidnode::prepareStep(c, .1, 0);
        EXPECT_NEAR(internalTransfer(state, 1, 2), expected, 1.e-13);
    }
    auto c = model();
    lidnode::initialize(c);
    for (auto& cell : c.node_subtypes.storages.lid_state[0].cells)
        if (cell.kind == LidNodeLayerKind::Media)
            cell.theta = cell.field_capacity;
    lidnode::prepareStep(c, .1, 0);
    EXPECT_DOUBLE_EQ(internalTransfer(c.node_subtypes.storages.lid_state[0], 1, 2), 0);
}
TEST(LidNodes, SurfaceEntryReusesModifiedGreenAmptAndRespondsToPonding) {
    double previous = 0;
    for (double surface_theta : {.1, .3}) {
        auto c = model();
        lidnode::initialize(c);
        auto& state = c.node_subtypes.storages.lid_state[0];
        state.cells[0].theta = surface_theta;
        state.surface_infil.F = .02;
        auto expected_state = state.surface_infil;
        const double head = surface_theta / .9 * .5;
        const double expected =
            infil::grnampt_getInfil(expected_state, 0, head, .1, InfilModel::MOD_GREEN_AMPT) * 100 *
            .1;
        lidnode::prepareStep(c, .1, 0);
        const double accepted = internalTransfer(state, 0, 1);
        EXPECT_NEAR(accepted, expected, 1.e-12);
        EXPECT_NEAR(state.surface_infil.F, .02 + accepted / 100, 1.e-12);
        EXPECT_GT(accepted, previous);
        previous = accepted;
    }
}
TEST(LidNodes, CapacityLimitAdvancesOnlyAcceptedInfiltrationHistory) {
    auto c = model();
    lidnode::initialize(c);
    auto& state = c.node_subtypes.storages.lid_state[0];
    state.cells[0].theta = .2;
    state.cells[1].theta = state.cells[1].porosity - 1.e-8;
    const double capacity =
        (state.cells[1].porosity - state.cells[1].theta) * state.cells[1].geometric_volume;
    const double old_f = state.surface_infil.F;
    lidnode::prepareStep(c, .1, 0);
    const double accepted = internalTransfer(state, 0, 1);
    EXPECT_NEAR(accepted, capacity, 1.e-14);
    EXPECT_NEAR(state.surface_infil.F - old_f, accepted / 100, 1.e-14);
    EXPECT_LT(state.surface_infil.F - old_f, 1.e-8);
}
TEST(LidNodes, ZeroConductivityIsAnImpermeableSurfaceReceiver) {
    auto c = model();
    c.lid_controls.node_layers[0][1].params[4] = 0;
    lidnode::initialize(c);
    auto& state = c.node_subtypes.storages.lid_state[0];
    state.cells[0].theta = .2;
    lidnode::prepareStep(c, 10, 0);
    EXPECT_DOUBLE_EQ(internalTransfer(state, 0, 1), 0);
    EXPECT_TRUE(std::isfinite(state.surface_infil.F));
    EXPECT_EQ(state.infiltration_cell, -1);
}
TEST(LidNodes, DrySurfaceRecoversHistoryWithoutDryingPhysicalMoisture) {
    auto c = model();
    lidnode::initialize(c);
    auto& state = c.node_subtypes.storages.lid_state[0];
    auto& ga = state.surface_infil;
    ga.F = .1;
    ga.Fu = std::min(.1, ga.Fumax);
    ga.saturated = true;
    const double old_f = ga.F, old_fu = ga.Fu;
    const double wet_floor = (ga.IMDmax - ga.IMD) * ga.Lu;
    lidnode::prepareStep(c, 10, 0);
    EXPECT_FALSE(ga.saturated);
    EXPECT_LT(ga.F, old_f);
    EXPECT_LT(ga.Fu, old_fu);
    EXPECT_GE(ga.Fu, wet_floor);
    EXPECT_GE(ga.F, 0);
    EXPECT_DOUBLE_EQ(internalTransfer(state, 0, 1), 0);
}
TEST(LidNodes, ZeroClimateConductivityMultiplierDoesNotAdvanceInfiltration) {
    auto c = model();
    lidnode::initialize(c);
    auto& state = c.node_subtypes.storages.lid_state[0];
    state.cells[0].theta = .2;
    c.climate_state.infil_factor = 0;
    const auto before = state.surface_infil;
    lidnode::prepareStep(c, 10, 0);
    EXPECT_DOUBLE_EQ(internalTransfer(state, 0, 1), 0);
    EXPECT_DOUBLE_EQ(state.surface_infil.F, before.F);
    EXPECT_DOUBLE_EQ(state.surface_infil.Fu, before.Fu);
    EXPECT_TRUE(std::isfinite(state.surface_infil.T));
}
TEST(LidNodes, ReversedMediaPortWettingDoesNotCountAsSurfaceInfiltration) {
    for (int trials : {1, 8}) {
        auto c = model();
        c.node_subtypes.storages.lid[0].initial_saturation = 0;
        lidnode::initialize(c);
        auto& state = c.node_subtypes.storages.lid_state[0];
        c.links.resize(1);
        c.links.node1[0] = 0;
        c.links.node2[0] = 1;
        c.links.offset1[0] = 1.4;
        const double before = state.held_volume;
        const double initial_deficit = state.surface_infil.IMD;
        for (int i = 0; i < trials; ++i) {
            lidnode::resetPorts(c);
            EXPECT_DOUBLE_EQ(lidnode::exchangePorts(c, 0, -1, 1), -1);
            EXPECT_DOUBLE_EQ(state.surface_infil.F, 0);
            EXPECT_DOUBLE_EQ(state.surface_infil.IMD, initial_deficit);
        }
        lidnode::finishStep(c);
        EXPECT_NEAR(state.held_volume - before, 1, 1.e-12);
        EXPECT_LT(state.surface_infil.IMD, initial_deficit);
        EXPECT_DOUBLE_EQ(state.surface_infil.F, 0);
        EXPECT_GT(state.surface_infil.Fu, 0);
    }
}
TEST(LidNodes, PartialBackwaterReconcilesDeficitAndSuppressesDryRecovery) {
    auto c = model();
    c.node_subtypes.storages.lid[0].initial_saturation = 0;
    lidnode::initialize(c);
    auto& state = c.node_subtypes.storages.lid_state[0];
    const double original = state.surface_infil.IMD;
    c.nodes.depth[0] = 1.2;
    c.nodes.volume[0] = node::getVolume(c.nodes, 0, 1.2, &c.tables, 0, &c.node_subtypes);
    const double before = state.held_volume + c.nodes.volume[0];
    lidnode::prepareStep(c, .1, 0);
    lidnode::finishStep(c);
    EXPECT_LT(state.surface_infil.IMD, original);
    const double wet = state.surface_infil.Fu;
    EXPECT_GT(wet, 0);
    for (int i = 0; i < 10; ++i)
        closedWetStep(c, .1, 0);
    EXPECT_GE(state.surface_infil.Fu, wet);
    EXPECT_NEAR(state.held_volume + c.nodes.volume[0], before, 1.e-10);
}
TEST(LidNodes, FullResaturationAndRecessionStartFromRemainingMoisture) {
    auto c = model();
    c.node_subtypes.storages.lid[0].initial_saturation = 0;
    lidnode::initialize(c);
    auto& state = c.node_subtypes.storages.lid_state[0];
    state.surface_infil.F = .1;
    c.nodes.depth[0] = 1.5;
    c.nodes.volume[0] = node::getVolume(c.nodes, 0, 1.5, &c.tables, 0, &c.node_subtypes);
    const double before = state.held_volume + c.nodes.volume[0];
    closedWetStep(c, .1, 0);
    EXPECT_DOUBLE_EQ(state.surface_infil.IMD, 0);
    EXPECT_DOUBLE_EQ(state.surface_infil.Fu, state.surface_infil.Fumax);
    EXPECT_DOUBLE_EQ(state.surface_infil.F, 0);
    EXPECT_NEAR(state.held_volume + c.nodes.volume[0], before, 1.e-10);
    // Recession is gradual in a routed model. The first exposed slice has
    // almost no deficit; it must not freeze the later event's initial state.
    double previous_deficit = 0;
    for (double depth : {1.4999, 1.4, 1.2, .7}) {
        c.nodes.volume[0] = node::getVolume(c.nodes, 0, depth, &c.tables, 0, &c.node_subtypes);
        lidnode::finishStep(c);
        EXPECT_GT(state.surface_infil.IMD, previous_deficit);
        previous_deficit = state.surface_infil.IMD;
    }
    EXPECT_NEAR(state.surface_infil.IMD, .45 - .2, 1.e-12);
    EXPECT_FALSE(state.surface_infil.saturated);
    EXPECT_DOUBLE_EQ(state.surface_infil.F, 0);
    // A second event sees the wet media, not the original wilting-point deficit.
    state.cells[0].theta = .1;
    const auto original = state.surface_infil;
    auto expected = original;
    const double expected_volume =
        infil::grnampt_getInfil(expected, 0, .1 / .9 * .5, .1, InfilModel::MOD_GREEN_AMPT) * 100 *
        .1;
    lidnode::prepareStep(c, .1, 0);
    EXPECT_NEAR(internalTransfer(state, 0, 1), expected_volume, 1.e-12);
}
TEST(LidNodes, V10HotstartExactlyContinuesInfiltrationAndMoisture) {
    auto original = model();
    lidnode::initialize(original);
    for (int i = 0; i < 10; ++i)
        closedWetStep(original, .1, 1);
    const auto path = (std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) /
                       "../../output/lid_nodes_2026_10_04/infiltration_v10.hsf")
                          .string();
    std::unique_ptr<HotStartFile> hs(HotStartManager::save(original, path));
    ASSERT_TRUE(hs);
    EXPECT_EQ(hs->header.version, 10u);
    hs.reset(HotStartManager::open(path));
    ASSERT_TRUE(hs);
    auto resumed = model();
    lidnode::initialize(resumed);
    ASSERT_EQ(HotStartManager::apply(*hs, resumed), 0);
    for (int i = 0; i < 20; ++i) {
        closedWetStep(original, .1, i < 10 ? .2 : 0);
        closedWetStep(resumed, .1, i < 10 ? .2 : 0);
    }
    const auto& a = original.node_subtypes.storages.lid_state[0];
    const auto& b = resumed.node_subtypes.storages.lid_state[0];
    EXPECT_DOUBLE_EQ(a.surface_infil.F, b.surface_infil.F);
    EXPECT_DOUBLE_EQ(a.surface_infil.Fu, b.surface_infil.Fu);
    EXPECT_DOUBLE_EQ(a.surface_infil.IMD, b.surface_infil.IMD);
    EXPECT_DOUBLE_EQ(a.surface_infil.T, b.surface_infil.T);
    EXPECT_DOUBLE_EQ(original.nodes.volume[0], resumed.nodes.volume[0]);
    for (std::size_t i = 0; i < a.cells.size(); ++i)
        EXPECT_DOUBLE_EQ(a.cells[i].theta, b.cells[i].theta);
    resumed.lid_controls.node_layers[0][1].params[4] *= 2;
    lidnode::initialize(resumed);
    EXPECT_GT(HotStartManager::apply(*hs, resumed), 0); // changed constitutive parameters
}
TEST(LidNodes, OlderHotstartExplicitlyReconstructsMissingInfiltrationHistory) {
    auto c = model();
    lidnode::initialize(c);
    closedWetStep(c, .1, 1);
    const auto path = (std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) /
                       "../../output/lid_nodes_2026_10_04/infiltration_v9.hsf")
                          .string();
    std::unique_ptr<HotStartFile> hs(HotStartManager::save(c, path));
    ASSERT_TRUE(hs);
    // Remove the V10 per-node history blocks from a saved file to produce
    // the actual V9 layout, then recompute its CRC.
    std::ifstream input(path, std::ios::binary);
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
    auto u32 = [&](std::size_t at) {
        uint32_t v;
        std::memcpy(&v, bytes.data() + at, 4);
        return v;
    };
    const uint32_t version = 9;
    std::memcpy(bytes.data() + 16, &version, 4);
    std::size_t at = 52;
    at += 4 + u32(at);
    const uint32_t nodes = u32(at);
    at += 4;
    for (uint32_t i = 0; i < nodes; ++i) {
        at += 4 + u32(at);
        at += 32; // name, depth/head/volume/age
        const uint32_t cells = u32(at);
        at += 12 + cells * 44;
        const uint32_t masses = u32(at);
        at += 4 + masses * 8;
        const uint32_t history = u32(at);
        bytes.erase(bytes.begin() + at, bytes.begin() + at + 4 + history * 8);
    }
    uint32_t crc = 0xffffffffu;
    for (std::size_t i = 0; i < bytes.size() - 4; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
    }
    crc ^= 0xffffffffu;
    std::memcpy(bytes.data() + bytes.size() - 4, &crc, 4);
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    output.close();
    hs.reset(HotStartManager::open(path));
    ASSERT_TRUE(hs);
    EXPECT_EQ(hs->header.version, 9u);
    auto restored = model();
    lidnode::initialize(restored);
    EXPECT_EQ(HotStartManager::apply(*hs, restored), 1);
    ASSERT_EQ(hs->warnings.size(), 1u);
    EXPECT_NE(hs->warnings[0].find("infiltration history reconstructed"), std::string::npos);
    EXPECT_NEAR(restored.nodes.volume[0] + lidnode::heldVolume(restored, 0),
                c.nodes.volume[0] + lidnode::heldVolume(c, 0), 1.e-12);
}

TEST(LidNodes, RoutedReversalResaturationRecessionAndSecondEventConserve) {
    const auto dir =
        std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) / "../../output/lid_nodes_2026_10_04";
    std::filesystem::create_directories(dir);
    const auto stem = (dir / "resaturation_second_event").string();
    std::ifstream fixture(std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) /
                          "data/lid_node_resaturation.inp");
    ASSERT_TRUE(fixture.good());
    std::ofstream(stem + ".inp") << fixture.rdbuf();
    SWMMEngine e;
    ASSERT_EQ(e.open((stem + ".inp").c_str(), (stem + ".rpt").c_str(), nullptr), 0);
    ASSERT_EQ(e.initialize(), 0);
    ASSERT_EQ(e.start(0), 0);
    std::ofstream samples(stem + ".csv");
    samples << "seconds,head,retained_ft3,mobile_ft3,flow_cfs,F_ft,IMD,Fu_ft,media_theta\n";
    samples.precision(17);
    int sample_step = 0;
    double t = 0;
    bool reversed = false, released = false, resaturated = false, second_infiltration = false;
    do {
        ASSERT_EQ(e.step(&t), 0);
        const auto& c = e.context();
        const auto& state = c.node_subtypes.storages.lid_state[0];
        if (++sample_step % 10 == 0) {
            double media_water = 0, media_geometry = 0;
            for (const auto& cell : state.cells)
                if (cell.kind == LidNodeLayerKind::Media) {
                    media_water += cell.theta * cell.geometric_volume;
                    media_geometry += cell.geometric_volume;
                }
            samples << (t > 0 ? t * 86400 : 360) << ',' << c.nodes.depth[0] << ','
                    << state.held_volume << ',' << c.nodes.volume[0] << ',' << c.links.flow[0]
                    << ',' << state.surface_infil.F << ',' << state.surface_infil.IMD << ','
                    << state.surface_infil.Fu << ',' << media_water / media_geometry << '\n';
        }
        reversed |= c.links.flow[0] < -.001;
        released |= c.links.flow[0] > .001;
        resaturated |= c.nodes.depth[0] > 1.5 && state.surface_infil.IMD == 0;
        second_infiltration |= t * 86400 > 180 && state.surface_infil.F > 1.e-6;
        const auto& b = c.mass_balance;
        const double stored = c.nodes.conc[0] * c.nodes.volume[0] + lidnode::heldMass(c, 0, 0);
        const double mass_in = b.qual_routing_init[0] + b.qual_routing_ex_in[0];
        const double mass_out = stored + b.qual_routing_outflow[0] + b.qual_routing_flood[0] +
                                b.qual_routing_reacted[0] + b.qual_routing_seep[0] +
                                b.qual_routing_final_dry[0];
        if (mass_in > 1)
            EXPECT_NEAR(mass_in, mass_out, mass_in * .001);
    } while (t > 0);
    ASSERT_EQ(e.end(), 0);
    EXPECT_TRUE(reversed);
    EXPECT_TRUE(released);
    EXPECT_TRUE(resaturated);
    EXPECT_TRUE(second_infiltration);
    const auto& b = e.context().mass_balance;
    EXPECT_NEAR(b.routing_init_storage + b.routing_external,
                b.routing_final_storage + b.routing_outflow + b.routing_flooding +
                    b.routing_evap_loss + b.routing_seep_loss,
                .005);
    EXPECT_TRUE(e.context().warnings.empty());
    e.close();
}

namespace {
/**
 * @brief Construct the basic stack with four-cell Richards media/aggregate flow enabled.
 *
 * Sets flow {true,4,1e-7,1e-5,30} and retention {.03,2,1.6,.5,1e-4} on media/aggregate. Does not
 * initialize/discretize runtime or run water exchange.
 * @return Owned uninitialized context derived from model(), with Richards flow/retention metadata
 *     and zero bottom conductivity.
 */
SimulationContext richardsModel() {
    auto c = model();
    c.lid_controls.node_layers[0].front().flow = {true, 4, 1.e-7, 1.e-5, 30};
    for (auto& l : c.lid_controls.node_layers[0])
        if (l.kind == LidNodeLayerKind::Media || l.kind == LidNodeLayerKind::Aggregate)
            l.retention = {.03, 2., 1.6, .5, 1.e-4};
    c.lid_controls.node_layers[0].back().params[0] = 0;
    return c;
}
/**
 * @brief Create the retained Richards verification artifact directory.
 *
 * Uses throwing create_directories, retains existing artifacts and propagates filesystem errors.
 * Does not change cwd.
 * @return OPENSWMM_TEST_SOURCE_DIR/../../verification/surface_subsurface_program_2026-10-05.
 */
std::filesystem::path richardsArtifacts() {
    const auto dir = std::filesystem::path(OPENSWMM_TEST_SOURCE_DIR) /
                     "../../verification/surface_subsurface_program_2026-10-05";
    std::filesystem::create_directories(dir);
    return dir;
}
}
TEST(LidNodes, RichardsOwnsPorousStorageAndConservesCapturedSupply) {
    auto c = richardsModel();
    lidnode::initialize(c);
    const auto& s = c.node_subtypes.storages.lid_state[0];
    ASSERT_TRUE(s.richards);
    ASSERT_EQ(s.cells.size(), 9u);
    const double initial = s.held_volume;
    EXPECT_DOUBLE_EQ(c.nodes.volume[0], 0);
    EXPECT_NEAR(node::getVolume(c.nodes, 0, 2, &c.tables, 0, &c.node_subtypes), 45, 1.e-12);
    EXPECT_DOUBLE_EQ(node::getDepth(c.nodes, 0, 0, &c.tables, 0, &c.node_subtypes), 1.5);
    for (int step = 0; step < 20; ++step) {
        c.nodes.lat_flow[0] = .05;
        lidnode::prepareStep(c, 10, 0);
        lidnode::resetPorts(c);
        lidnode::finishStep(c);
        EXPECT_NEAR(c.nodes.volume[0] + lidnode::heldVolume(c, 0), initial + .5 * (step + 1),
                    1.e-7);
        EXPECT_DOUBLE_EQ(c.nodes.lat_flow[0], .05);
        EXPECT_NEAR(s.richards_report.balance, 0, 1.e-9);
        for (std::size_t i = 1; i < s.cells.size(); ++i)
            EXPECT_TRUE(std::isfinite(s.richards_pressure[i]));
    }
    EXPECT_GT(s.cells[1].theta, s.cells[4].theta);
}
#ifdef OPENSWMM_HAS_2D
namespace {
using namespace openswmm::twoD;
struct MeshLidRig {
    SimulationContext c;
    MeshData mesh;
    InertialEdges edges;
    SolverOptions2D options;
    SubsurfaceConfig config;
    SubsurfaceSolver gw;
    SurfaceStateData surface;
    std::vector<int> nodes;
    /**
     * @brief Initialize Richards storage nodes coupled to a minimal 2D aquifer fixture.
     *
     * Owns context/mesh/edges/options/subsurface/surface state. Initializes each LID at native depth1.6
     * ft/invert-10 ft, replaces bottom mode with MeshAquifer, creates fixed soil/table metadata, maps
     * one-m2 bed contacts and assigns one tier with a one-second base. Throws on LID errors or aquifer
     * initialization diagnostic; leaves warnings unchecked. Synthetic mesh has assigned areas/bed
     * values rather than a full vertex-built surface. Member lifetimes retain all solver dependencies;
     * no timestep is fired here.
     *
     * @param[in] count Positive LID-storage count, with node0 plus nodes2..count and outfall node1;
     *     derived sizes must fit indices/storage.
     * @param[in] si Use CMS authored layer/storage coefficients with selected inch-to-mm conversions
     *     before native initialization.
     * @param[in] closure Groundwater closure applied to the configured aquifer.
     * @param[in] aquifer_cells Positive number of one-m2 aquifer cells; sufficient for all separate bed
     *     assignments.
     * @param[in] separate_beds Assign each storage its own aquifer cell (0,n-1) when true; otherwise
     *     all share cell0.
     */
    explicit MeshLidRig(int count = 1, bool si = false, GwClosure closure = GwClosure::CLOSED_FORM,
                        int aquifer_cells = 1, bool separate_beds = false)
        : c(richardsModel()) {
        c.nodes.resize(count + 1);
        c.nodes.type[0] = NodeType::STORAGE;
        c.nodes.type[1] = NodeType::OUTFALL;
        nodes.push_back(0);
        for (int n = 2; n <= count; ++n) {
            c.node_names.add("S" + std::to_string(n));
            c.node_subtypes.set_node_type(c.nodes, n, NodeType::STORAGE);
            nodes.push_back(n);
        }
        if (si) {
            c.options.flow_units = FlowUnits::CMS;
            for (auto& l : c.lid_controls.node_layers[0]) {
                if (l.kind != LidNodeLayerKind::Bottom)
                    l.params[0] *= 25.4;
                if (l.kind == LidNodeLayerKind::Media) {
                    l.params[4] *= 25.4;
                    l.params[6] *= 25.4;
                }
                if (l.kind == LidNodeLayerKind::Aggregate)
                    l.params[2] *= 25.4;
            }
        }
        for (int n : nodes) {
            const int r = c.node_subtypes.storage_row(n);
            auto& st = c.node_subtypes.storages;
            st.c[r] = 100 * (si ? ucf::Ucf[ucf::VOLUME][1] / ucf::Ucf[ucf::LENGTH][1] : 1);
            st.lid[r] = {0, 10};
            st.evap_frac[r] = 1;
            c.nodes.full_depth[n] = 2;
            c.nodes.init_depth[n] = c.nodes.depth[n] = 1.6;
            c.nodes.invert_elev[n] = -10;
        }
        c.nodes.invert_elev[1] = -10;
        lidnode::initialize(c);
        if (!c.errors.empty())
            throw std::runtime_error(c.errors.front());
        for (int n : nodes)
            c.node_subtypes.storages.lid[c.node_subtypes.storage_row(n)].bottom =
                LidNodeBottom::MeshAquifer;
        mesh.resize_triangles(aquifer_cells);
        mesh.size_neighbours();
        mesh.size_geometry();
        for (int i = 0; i < aquifer_cells; ++i) {
            mesh.tri_area[i] = 1;
            mesh.tri_cz[i] = 0;
        }
        edges.build(mesh);
        surface.resize(aquifer_cells, 0);
        config.options.closure = closure;
        config.options.force_closed_form = true;
        config.options.gw_et = "NONE";
        GwAquiferRow row;
        row.Ks = .001;
        row.zs = 4;
        row.hg0 = 2;
        row.theta_s = .45;
        row.theta_r = .1;
        row.alpha = 2;
        config.rows.push_back(row);
        for (int n : nodes) {
            GwNodeBed b;
            b.node = n;
            b.cell = separate_beds ? (n == 0 ? 0 : n - 1) : 0;
            b.area = 1;
            b.Kc = .0001;
            b.dC = .15;
            config.node_beds.push_back(b);
        }
        std::vector<std::string> warnings;
        GwUnitFactors units;
        if (auto error = gw.initialize(mesh, edges, options, units, c.n_nodes(), config, warnings);
            !error.empty())
            throw std::runtime_error(error);
        gw.assignTiers(1, 1);
    }
    /**
     * @brief Measure combined aquifer and owned-node water storage.
     *
     * Reads initialized fixture state without mutation; excludes surface water and outfall storage.
     * Nodes/arrays must remain consistent with construction.
     * @return Groundwater liveStorage in m3 plus each selected node mobile+held volume converted from
     *     ft3 by 0.028316846592.
     */
    double water() const {
        double w = gw.state().liveStorage();
        for (int n : nodes)
            w += (c.nodes.volume[n] + lidnode::heldVolume(c, n)) * .028316846592;
        return w;
    }
};
/**
 * @brief Encode native groundwater runtime for exact preservation comparisons.
 *
 * Uses component serialization without a separate envelope/model identity/checksum layer. Does not
 * run physics; checkpoint/archive exceptions propagate.
 *
 * @param[in] gw Initialized stable subsurface solver at a checkpoint-compatible boundary; no
 *     concurrent mutation.
 * @return Owned native archive bytes produced by gw.checkpoint(model=false).
 */
std::string aquiferSnapshot(SubsurfaceSolver& gw) {
    detail::CompletedSourceArchive a;
    gw.checkpoint(a, false);
    return a.bytes();
}
/**
 * @brief Compare selected Richards LID water, port and routing-history fields.
 *
 * Checks water/pressure/port deltas, completed/mesh times, pending/routed flags,
 * held/treated/captured/evaporated quantities and every quality-port link/cell/volume. Fatal
 * port-size assertion prevents indexing a mismatched port vector. Does not compare every LID field
 * or mutate either input.
 *
 * @param[in] a Reference LID state.
 * @param[in] b Candidate state expected to preserve the selected fields.
 */
void expectMeshStateUnchanged(const LidNodeState& a, const LidNodeState& b) {
    EXPECT_EQ(a.richards_water, b.richards_water);
    EXPECT_EQ(a.richards_pressure, b.richards_pressure);
    EXPECT_EQ(a.port_delta, b.port_delta);
    EXPECT_DOUBLE_EQ(a.mobile_delta, b.mobile_delta);
    EXPECT_DOUBLE_EQ(a.richards_completed_time, b.richards_completed_time);
    EXPECT_DOUBLE_EQ(a.richards_mesh_start, b.richards_mesh_start);
    EXPECT_EQ(a.richards_mesh_pending_finish, b.richards_mesh_pending_finish);
    EXPECT_EQ(a.richards_mesh_routed, b.richards_mesh_routed);
    EXPECT_DOUBLE_EQ(a.held_volume, b.held_volume);
    EXPECT_DOUBLE_EQ(a.treated_volume, b.treated_volume);
    EXPECT_DOUBLE_EQ(a.captured_flow, b.captured_flow);
    EXPECT_DOUBLE_EQ(a.evap_volume, b.evap_volume);
    ASSERT_EQ(a.quality_ports.size(), b.quality_ports.size());
    for (std::size_t k = 0; k < a.quality_ports.size(); ++k) {
        EXPECT_EQ(a.quality_ports[k].link, b.quality_ports[k].link);
        EXPECT_EQ(a.quality_ports[k].cell, b.quality_ports[k].cell);
        EXPECT_DOUBLE_EQ(a.quality_ports[k].volume, b.quality_ports[k].volume);
    }
}
/**
 * @brief Sum a Richards node's porous-cell water, ft3, excluding the surface row.
 * @param[in] s Richards LID state.
 * @return Water held in cells 1..n-1.
 */
double porousWater(const LidNodeState& s) {
    return std::accumulate(s.richards_water.begin() + 1, s.richards_water.end(), 0.);
}
/**
 * @brief Compare selected hydraulic arrays and every reference storage LID state.
 *
 * Checks node water/head/depth/full-volume/flow/loss/bed arrays, link flow/depth/volume, storage
 * loss vectors and calls expectMeshStateUnchanged per reference row. Does not assert LID-row count
 * equality or compare all context fields; no mutation occurs.
 *
 * @param[in] a Reference context with storage LID rows.
 * @param[in] b Candidate with at least as many LID-state rows as a; unchecked before row indexing.
 */
void expectMeshRoutingUnchanged(const SimulationContext& a, const SimulationContext& b) {
    EXPECT_EQ(a.nodes.volume, b.nodes.volume);
    EXPECT_EQ(a.nodes.depth, b.nodes.depth);
    EXPECT_EQ(a.nodes.head, b.nodes.head);
    EXPECT_EQ(a.nodes.full_volume, b.nodes.full_volume);
    EXPECT_EQ(a.nodes.rpt_full_volume, b.nodes.rpt_full_volume);
    EXPECT_EQ(a.nodes.inflow, b.nodes.inflow);
    EXPECT_EQ(a.nodes.outflow, b.nodes.outflow);
    EXPECT_EQ(a.nodes.losses, b.nodes.losses);
    EXPECT_EQ(a.nodes.lat_flow, b.nodes.lat_flow);
    EXPECT_EQ(a.nodes.aquifer2d_bed, b.nodes.aquifer2d_bed);
    EXPECT_EQ(a.links.flow, b.links.flow);
    EXPECT_EQ(a.links.depth, b.links.depth);
    EXPECT_EQ(a.links.volume, b.links.volume);
    EXPECT_EQ(a.node_subtypes.storages.evap_loss, b.node_subtypes.storages.evap_loss);
    EXPECT_EQ(a.node_subtypes.storages.exfil_loss, b.node_subtypes.storages.exfil_loss);
    for (std::size_t r = 0; r < a.node_subtypes.storages.lid_state.size(); ++r)
        expectMeshStateUnchanged(a.node_subtypes.storages.lid_state[r],
                                 b.node_subtypes.storages.lid_state[r]);
}
}
TEST(RichardsMeshNodes, PublishesRealPressureGeometryForcingAndEtWithoutOutsideOrGenericPayments) {
    for (auto closure : {GwClosure::CLOSED_FORM, GwClosure::ENSLAVED, GwClosure::SIGMA}) {
        MeshLidRig rig(1, false, closure);
        auto& c = rig.c;
        c.nodes.lat_flow[0] = .01;
        const double initial = rig.water(), head = lidnode::portDepth(c, 0, .1);
        auto accepted =
            lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 1e-6, rig.nodes);
        ASSERT_TRUE(accepted.error.empty()) << accepted.error;
        auto& s = c.node_subtypes.storages.lid_state[0];
        EXPECT_NEAR(s.richards_report.inflow, .01 * .2 * .028316846592, 1e-14);
        EXPECT_GT(s.richards_report.evaporation, 0);
        EXPECT_GT(lidnode::portDepth(c, 0, .1), head);
        EXPECT_NEAR(c.nodes.head[0], c.nodes.invert_elev[0] + c.nodes.depth[0], 1e-14);
        EXPECT_NEAR(c.nodes.full_volume[0], 45, 1e-10);
        EXPECT_DOUBLE_EQ(c.nodes.rpt_full_volume[0], c.nodes.full_volume[0]);
        EXPECT_DOUBLE_EQ(s.richards_completed_time, .2);
        EXPECT_TRUE(s.richards_mesh_pending_finish);
        EXPECT_DOUBLE_EQ(s.richards_bottom_loss, 0);
        EXPECT_EQ(rig.gw.nodeExchangeVolumes(), std::vector<double>(2, 0));
        EXPECT_TRUE(c.nodes.aquifer2d_bed[0]);
        EXPECT_DOUBLE_EQ(c.nodes.coupling_volume[0], 0);
        EXPECT_NEAR(c.nodes.lat_flow[0], 0, 1e-14);
        EXPECT_NEAR(initial + s.richards_report.inflow - rig.water() -
                        s.richards_report.evaporation - rig.gw.state().led_deep -
                        rig.gw.state().led_et,
                    0, 1e-10);
        const double evap = s.evap_volume;
        lidnode::resetPorts(c);
        lidnode::finishStep(c);
        EXPECT_NEAR(c.nodes.lat_flow[0], .01, 1e-14);
        EXPECT_NEAR(c.node_subtypes.storages.evap_loss[0], evap, 1e-14);
        EXPECT_DOUBLE_EQ(c.node_subtypes.storages.exfil_loss[0], 0);
        EXPECT_FALSE(s.richards_mesh_pending_finish);
        const auto water = s.richards_water;
        EXPECT_THROW(lidnode::finishStep(c), std::runtime_error);
        EXPECT_EQ(s.richards_water, water);
    }
}
TEST(RichardsMeshNodes, CurrentPortRulesUseTheAcceptedPorousHeadAndFinishWaterOnce) {
    MeshLidRig rig;
    auto& c = rig.c;
    c.links.resize(1);
    c.links.node1[0] = 0;
    c.links.node2[0] = 1;
    c.links.offset1[0] = 1;
    c.nodes.depth[1] = 4;
    const double initial = rig.water();
    auto accepted =
        lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    ASSERT_TRUE(accepted.error.empty()) << accepted.error;
    lidnode::resetPorts(c);
    const double q = lidnode::exchangePorts(c, 0, -100, .2);
    ASSERT_LT(q, 0);
    const int cell = lidnode::portCell(c.node_subtypes.storages.lid_state[0], 1);
    ASSERT_GT(cell, 0);
    const double received = -q * .2;
    EXPECT_NEAR(c.node_subtypes.storages.lid_state[0].port_delta[cell], received, 1e-14);
    lidnode::finishStep(c);
    EXPECT_GT(lidnode::portDepth(c, 0, 1), c.nodes.depth[0]);
    EXPECT_NEAR(initial + received * .028316846592 - rig.water() - rig.gw.state().led_deep -
                    rig.gw.state().led_et,
                0, 1e-10);
    EXPECT_EQ(c.node_subtypes.storages.lid_state[0].port_delta, std::vector<double>(9, 0));
    EXPECT_DOUBLE_EQ(c.node_subtypes.storages.lid_state[0].mobile_delta, 0);
    auto next = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, .2, .4, 0, rig.nodes);
    EXPECT_TRUE(next.error.empty()) << next.error;
}
TEST(RichardsMeshNodes, SiAndUsInputsPublishEquivalentPhysicalOwners) {
    MeshLidRig us, si(1, true);
    us.c.nodes.lat_flow[0] = si.c.nodes.lat_flow[0] = .01;
    auto a = lidnode::acceptRichardsNodesAtFiring(us.c, us.gw, us.surface, 0, .2, 0, us.nodes);
    auto b = lidnode::acceptRichardsNodesAtFiring(si.c, si.gw, si.surface, 0, .2, 0, si.nodes);
    ASSERT_TRUE(a.error.empty()) << a.error;
    ASSERT_TRUE(b.error.empty()) << b.error;
    const auto& x = us.c.node_subtypes.storages.lid_state[0];
    const auto& y = si.c.node_subtypes.storages.lid_state[0];
    for (std::size_t k = 1; k < x.cells.size(); ++k) {
        EXPECT_NEAR(x.richards_water[k], y.richards_water[k], 1e-10);
        EXPECT_NEAR(x.richards_pressure[k], y.richards_pressure[k], 1e-8);
    }
    EXPECT_NEAR(us.c.nodes.volume[0], si.c.nodes.volume[0], 1e-10);
    EXPECT_NEAR(a.trial.receipts[0].accepted_up, b.trial.receipts[0].accepted_up, 1e-12);
}
TEST(RichardsMeshNodes, NativeDynamicWaveBackwaterPortsFinishAcceptedNodeIntervals) {
    const auto stem = (richardsArtifacts() / "mesh_richards_dynamic_wave").string();
    std::ofstream f(stem + ".inp");
    f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2004\nEND_DATE 01/01/2004\nEND_TIME 00:01:00\nROUTING_STEP 1\nVARIABLE_STEP 0\nREPORT_STEP 00:00:10\nIGNORE_QUALITY YES\n"
      << "[STORAGE]\nS -10 2 1.6 FUNCTIONAL 0 0 100 0 0\n[OUTFALLS]\nO -10 FIXED -7.5 NO\n[CONDUITS]\nD S O 10 .013 .75 0 0 0\n[XSECTIONS]\nD CIRCULAR .1 0 0 0 1\n"
      << "[LID_CONTROLS]\nStack NODE\nStack SURFACE 6 .1\nStack MEDIA 12 .45 .2 .08 2 10 3\nStack AGGREGATE 6 .4 100\nStack BOTTOM 0 0\n[LID_NODES]\nS Stack 10\n"
      << "[LID_RICHARDS]\nStack OPTIONS 4 1e-7 1e-5 30\nStack 2 .03 2 1.6 .5 .0001\nStack 3 .03 2 1.6 .5 .0001\n";
    f.close();
    SWMMEngine engine;
    ASSERT_EQ(engine.open((stem + ".inp").c_str(), (stem + ".rpt").c_str(), nullptr), 0);
    ASSERT_EQ(engine.initialize(), 0);
    auto& c = engine.context();
    // Exercise the internal bridge without enabling the unqualified production scheduler.
    c.node_subtypes.storages.lid[0].bottom = LidNodeBottom::MeshAquifer;
    MeshLidRig aquifer;
    Router router;
    router.init(c, RouteModel::DYNWAVE);
    for (int step = 0; step < 3; ++step) {
        c.nodes.save_state();
        c.links.save_state();
        const double start = step * .2, end = (step + 1) * .2;
        auto accepted = lidnode::acceptRichardsNodesAtFiring(c, aquifer.gw, aquifer.surface, start,
                                                             end, 0, {0});
        ASSERT_TRUE(accepted.error.empty()) << accepted.error;
        if (!step)
            EXPECT_THROW(router.enableCheckpointing(c), std::runtime_error);
        const auto prepared = c.node_subtypes.storages.lid_state[0].richards_water;
        EXPECT_GT(router.step(c, .2), 0);
        EXPECT_LT(c.links.flow[0], 0);
        auto& state = c.node_subtypes.storages.lid_state[0];
        ASSERT_FALSE(state.quality_ports.empty());
        double received = 0;
        for (const auto& port : state.quality_ports)
            received += port.volume;
        EXPECT_GT(received, 0);
        EXPECT_TRUE(state.richards_mesh_routed);
        const auto routed = c;
        EXPECT_THROW(router.step(c, .2), std::runtime_error);
        expectMeshRoutingUnchanged(routed, c);
        EXPECT_THROW(lidnode::resetPorts(c), std::runtime_error);
        expectMeshRoutingUnchanged(routed, c);
        EXPECT_THROW(lidnode::exchangePorts(c, 0, -.001, .2), std::runtime_error);
        expectMeshRoutingUnchanged(routed, c);
        lidnode::finishRichardsNodes(c, start, end, {0});
        EXPECT_NEAR(state.held_volume - std::accumulate(prepared.begin() + 1, prepared.end(), 0.),
                    received, 1e-10);
        EXPECT_DOUBLE_EQ(c.node_subtypes.storages.exfil_loss[0], 0);
        EXPECT_EQ(aquifer.gw.nodeExchangeVolumes(), std::vector<double>(2, 0));
        EXPECT_FALSE(state.richards_mesh_pending_finish);
        EXPECT_DOUBLE_EQ(state.richards_completed_time, end);
        EXPECT_GT(lidnode::portDepth(c, 0, .75), c.nodes.depth[0]);
        c.current_time = end;
    }
    EXPECT_EQ(engine.close(), 0);
}
TEST(RichardsMeshRuntime, PendingGrossReceiptsWaitForGroundwaterAndRecoverExactly) {
    for (auto closure : {GwClosure::CLOSED_FORM, GwClosure::ENSLAVED, GwClosure::SIGMA})
        for (int direction : {-1, 1}) {
            MeshLidRig rig(3, false, closure);
            auto& c = rig.c;
            auto& gw = rig.gw;
            for (int n : rig.nodes)
                c.nodes.invert_elev[n] = direction < 0 ? -10 : 0;
            ASSERT_EQ(gw.configureLidReceipts({0, 1, 2}), "");
            const double initial = rig.water();
            ASSERT_NO_THROW(lidnode::prepareMeshRichardsStep(c, gw, rig.surface, .2, 0));
            ASSERT_NO_THROW(lidnode::finishStep(c));
            c.current_time = .2;
            EXPECT_GT(std::abs(gw.pendingLidWater()), 0);
            const auto pending = gw.pendingLidWater();
            EXPECT_NEAR(rig.water() + pending, initial, 1e-9);
            auto restored = gw;
            detail::CompletedSourceArchive out;
            gw.checkpoint(out, false);
            detail::CompletedSourceArchive in(out.bytes());
            ASSERT_NO_THROW(restored.checkpoint(in, false));
            in.finish();
            EXPECT_EQ(aquiferSnapshot(restored), aquiferSnapshot(gw));
            ASSERT_NO_THROW(gw.fireGwCells(0, .1, rig.surface, 0, .1));
            EXPECT_EQ(gw.pendingLidWater(), pending);
            EXPECT_EQ(gw.state().led_node, 0);
            EXPECT_NEAR(rig.water() + gw.pendingLidWater(), initial, 1e-9);
            for (int k = 1; k < 5; ++k) {
                ASSERT_NO_THROW(lidnode::prepareMeshRichardsStep(c, gw, rig.surface, .2, 0));
                ASSERT_NO_THROW(lidnode::finishStep(c));
                c.current_time += .2;
            }
            EXPECT_EQ(gw.cellCompletedTime(0), .1);
            EXPECT_NEAR(rig.water() + gw.pendingLidWater(), initial, 1e-9);
            const auto before = gw.pendingLidWater();
            ASSERT_NO_THROW(gw.fireGwCells(0, .9, rig.surface, .1, 1));
            EXPECT_EQ(gw.pendingLidWater(), 0);
            EXPECT_NEAR(gw.state().led_node, -before, 1e-12);
            EXPECT_EQ(gw.nodeRefunds(), 0);
            EXPECT_NEAR(rig.water(), initial, 1e-9);
            EXPECT_EQ(gw.nodeExchangeVolumes(), std::vector<double>(4, 0));
            EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-10);
        }
}
TEST(RichardsMeshRuntime, FutureWithdrawalsSurviveCompetingEvaporationAndDeepLoss) {
    for (auto closure : {GwClosure::CLOSED_FORM, GwClosure::ENSLAVED, GwClosure::SIGMA}) {
        SCOPED_TRACE(int(closure));
        MeshLidRig rig(1, false, closure);
        auto& gw = rig.gw;
        rig.config.options.gw_et = "BOTH";
        std::vector<std::string> warnings;
        GwUnitFactors units;
        ASSERT_EQ(gw.initialize(rig.mesh, rig.edges, rig.options, units, rig.c.n_nodes(),
                                rig.config, warnings),
                  "");
        gw.assignTiers(1, 1);
        ASSERT_EQ(gw.configureLidReceipts({0}), "");
        SubsurfaceSolver::NodeWaterBudget budget;
        ASSERT_EQ(gw.nodeWaterBudget(0, 1, budget), "");
        const double reserved = budget.donor * .8;
        ASSERT_GT(reserved, 0);
        RichardsBedReceipt receipt;
        receipt.node = 0;
        receipt.bed = 0;
        receipt.cell = 0;
        receipt.requested_up = receipt.reserved_up = receipt.accepted_up = reserved;
        ASSERT_EQ(gw.retainLidReceipts(0, 1, {receipt}), "");
        // Demands arrive after the LID has reserved its completed interval.
        // An earlier aquifer firing must leave that future claim funded.
        gw.state().et_pending[0] = 10;
        gw.state().c_loss[0] = 10;
        ASSERT_NO_THROW(gw.fireGwCells(0, .5, rig.surface, 0, .5));
        EXPECT_EQ(gw.pendingBedUp(0), reserved);
        EXPECT_EQ(gw.state().led_node, 0);
        EXPECT_GT(gw.state().led_deep + gw.state().led_et, 0);
        ASSERT_NO_THROW(gw.fireGwCells(0, .5, rig.surface, .5, 1));
        EXPECT_EQ(gw.pendingBedUp(0), 0);
        EXPECT_EQ(gw.nodeRefunds(), 0);
        EXPECT_NEAR(gw.state().led_node, reserved, 1e-12);
        EXPECT_NEAR(gw.state().continuityResidual(), 0, 1e-10);
    }
}
TEST(RichardsMeshNodes, VectorPublicationIsStableAcrossCallerOrderAndPackingBoundary) {
    MeshLidRig a(65), b(65);
    for (int n : a.nodes) {
        a.c.nodes.lat_flow[n] = b.c.nodes.lat_flow[n] = .001;
    }
    auto reversed = b.nodes;
    std::reverse(reversed.begin(), reversed.end());
    auto x = lidnode::acceptRichardsNodesAtFiring(a.c, a.gw, a.surface, 0, .2, 0, a.nodes);
    auto y = lidnode::acceptRichardsNodesAtFiring(b.c, b.gw, b.surface, 0, .2, 0, reversed);
    ASSERT_TRUE(x.error.empty()) << x.error;
    ASSERT_TRUE(y.error.empty()) << y.error;
    ASSERT_EQ(x.trial.receipts.size(), 65u);
    for (int n : a.nodes) {
        const int r = a.c.node_subtypes.storage_row(n);
        EXPECT_EQ(a.c.node_subtypes.storages.lid_state[r].richards_water,
                  b.c.node_subtypes.storages.lid_state[r].richards_water);
        EXPECT_DOUBLE_EQ(a.c.nodes.volume[n], b.c.nodes.volume[n]);
    }
    EXPECT_EQ(a.gw.state().hg, b.gw.state().hg);
    EXPECT_EQ(a.gw.richardsBedUpCumulative(), b.gw.richardsBedUpCumulative());
}
TEST(RichardsMeshNodes, LateInvalidNodeAndUnfinishedPortsLeaveEveryOwnerUntouched) {
    MeshLidRig rig(2);
    auto& c = rig.c;
    const auto w0 = c.node_subtypes.storages.lid_state[0].richards_water;
    const auto w1 = c.node_subtypes.storages.lid_state[1].richards_water;
    const auto snapshot = aquiferSnapshot(rig.gw);
    const auto mobile = c.nodes.volume;
    c.node_subtypes.storages.lid_state[1].cells.back().layer = 999;
    auto bad = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    EXPECT_FALSE(bad.error.empty());
    EXPECT_EQ(aquiferSnapshot(rig.gw), snapshot);
    EXPECT_EQ(c.nodes.volume, mobile);
    EXPECT_EQ(c.node_subtypes.storages.lid_state[0].richards_water, w0);
    EXPECT_EQ(c.node_subtypes.storages.lid_state[1].richards_water, w1);
    c.node_subtypes.storages.lid_state[1].cells.back().layer = 3;
    c.node_subtypes.storages.lid_state[0].port_delta[1] = .01;
    bad = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    EXPECT_NE(bad.error.find("unfinished"), std::string::npos);
    EXPECT_EQ(aquiferSnapshot(rig.gw), snapshot);
    EXPECT_EQ(c.nodes.volume, mobile);
    c.node_subtypes.storages.lid_state[0].port_delta[1] = 0;
    bad = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    EXPECT_TRUE(bad.error.empty()) << bad.error;
}
TEST(RichardsMeshNodes, ReplayMissingFinishAndUnqualifiedOrdinaryPreparationCannotAdvanceClocks) {
    MeshLidRig rig;
    auto& c = rig.c;
    auto accepted =
        lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    ASSERT_TRUE(accepted.error.empty()) << accepted.error;
    const auto water = c.node_subtypes.storages.lid_state[0].richards_water;
    const auto hg = rig.gw.state().hg;
    auto failed =
        lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, .2, .4, 0, rig.nodes);
    EXPECT_NE(failed.error.find("unfinished"), std::string::npos);
    EXPECT_EQ(rig.gw.state().hg, hg);
    EXPECT_EQ(c.node_subtypes.storages.lid_state[0].richards_water, water);
    EXPECT_THROW(lidnode::prepareStep(c, .2, 0), std::runtime_error);
    EXPECT_EQ(c.node_subtypes.storages.lid_state[0].richards_water, water);
    lidnode::finishStep(c);
    failed = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    EXPECT_FALSE(failed.error.empty());
    EXPECT_DOUBLE_EQ(c.node_subtypes.storages.lid_state[0].richards_completed_time, .2);
    EXPECT_DOUBLE_EQ(rig.gw.cellCompletedTime(0), .2);
}
TEST(RichardsMeshNodes, ForcingAboveHydraulicCapacityCannotPublishWaterOrOwnership) {
    MeshLidRig rig(2);
    auto& c = rig.c;
    c.nodes.lat_flow[rig.nodes.back()] = 1000;
    for (auto& cell : c.node_subtypes.storages.lid_state[1].cells)
        cell.conductivity = 0;
    const auto water0 = c.node_subtypes.storages.lid_state[0].richards_water;
    const auto water1 = c.node_subtypes.storages.lid_state[1].richards_water;
    const auto mobile = c.nodes.volume, forcing = c.nodes.lat_flow;
    const auto flags = c.nodes.aquifer2d_bed;
    const auto snapshot = aquiferSnapshot(rig.gw);
    auto refused =
        lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    EXPECT_NE(refused.error.find("final hydraulic owner bounds"), std::string::npos);
    EXPECT_EQ(aquiferSnapshot(rig.gw), snapshot);
    EXPECT_EQ(c.nodes.volume, mobile);
    EXPECT_EQ(c.nodes.lat_flow, forcing);
    EXPECT_EQ(c.nodes.aquifer2d_bed, flags);
    EXPECT_EQ(c.node_subtypes.storages.lid_state[0].richards_water, water0);
    EXPECT_EQ(c.node_subtypes.storages.lid_state[1].richards_water, water1);
    for (const auto& state : c.node_subtypes.storages.lid_state) {
        EXPECT_DOUBLE_EQ(state.richards_completed_time, 0);
        EXPECT_FALSE(state.richards_mesh_pending_finish);
    }
}
TEST(RichardsMeshNodes, BadAcceptedPortStateRefusesTheWholeFinishBeforeAnyLayerChanges) {
    MeshLidRig rig(2);
    auto& c = rig.c;
    auto accepted =
        lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    ASSERT_TRUE(accepted.error.empty()) << accepted.error;
    auto& a = c.node_subtypes.storages.lid_state[0];
    auto& b = c.node_subtypes.storages.lid_state[1];
    a.port_delta[1] = .00001;
    b.port_delta[1] = -100;
    const auto wa = a.richards_water, wb = b.richards_water;
    EXPECT_THROW(lidnode::finishStep(c), std::runtime_error);
    EXPECT_EQ(a.richards_water, wa);
    EXPECT_EQ(b.richards_water, wb);
    EXPECT_TRUE(a.richards_mesh_pending_finish);
    EXPECT_TRUE(b.richards_mesh_pending_finish);
    b.port_delta[1] = 0;
    EXPECT_NO_THROW(lidnode::finishStep(c));
    EXPECT_NE(a.richards_water, wa);
}
TEST(RichardsMeshNodes, LegacyAndV11HotstartsCannotDiscardJointOwnersOrTruncateExistingFiles) {
    MeshLidRig rig;
    const auto path = (richardsArtifacts() / "mesh_hotstart_guard.hsf").string();
    {
        std::ofstream f(path, std::ios::binary);
        f << "preserved";
    }
    EXPECT_EQ(HotStartManager::save(rig.c, path), nullptr);
    EXPECT_EQ(HotStartManager::save(rig.c, nullptr, nullptr, path), nullptr);
    EXPECT_NE(HotStartManager::save_legacy_routing(path, rig.c), 0);
    std::ifstream f(path, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(f), {}), "preserved");
    auto normal = richardsModel();
    lidnode::initialize(normal);
    const auto valid = (richardsArtifacts() / "mesh_guard_current.hsf").string();
    std::unique_ptr<HotStartFile> hs(HotStartManager::save(normal, valid));
    ASSERT_TRUE(hs);
    const auto water = rig.c.node_subtypes.storages.lid_state[0].richards_water;
    EXPECT_NE(HotStartManager::apply(*hs, rig.c), 0);
    EXPECT_NE(HotStartManager::apply(*hs, rig.c, nullptr, nullptr), 0);
    EXPECT_NE(HotStartManager::apply_legacy_routing(path, rig.c), 0);
    EXPECT_EQ(rig.c.node_subtypes.storages.lid_state[0].richards_water, water);
}
TEST(RichardsMeshNodes, TierAdoptionKeepsSlowerOrdinaryReceiversAndNodeFinishIndependent) {
    MeshLidRig rig(1, false, GwClosure::CLOSED_FORM, 2);
    auto& c = rig.c;
    rig.gw.state().dt_cell = {.2, .4};
    rig.gw.assignTiers(.2, 2);
    rig.gw.bookLinkSeepage(1, .001);
    for (int step = 0; step < 2; ++step) {
        auto accepted = lidnode::acceptRichardsNodesForTier(c, rig.gw, rig.surface, 0, step * .2,
                                                            (step + 1) * .2, 0, rig.nodes);
        ASSERT_TRUE(accepted.error.empty()) << accepted.error;
        lidnode::resetPorts(c);
        lidnode::finishStep(c);
        EXPECT_DOUBLE_EQ(rig.gw.cellCompletedTime(1), 0);
        EXPECT_DOUBLE_EQ(rig.gw.state().lacc[1], .001);
    }
    auto ordinary = acceptRichardsBedsForTier(rig.gw, rig.surface, 1, 0, .4, {});
    ASSERT_TRUE(ordinary.error.empty()) << ordinary.error;
    EXPECT_DOUBLE_EQ(rig.gw.cellCompletedTime(1), .4);
    EXPECT_EQ(rig.gw.tierFirings(), (std::vector<long>{2, 1}));
    EXPECT_EQ(rig.gw.state().tier, (std::vector<uint8_t>{0, 1}));
    EXPECT_DOUBLE_EQ(c.node_subtypes.storages.lid_state[0].richards_completed_time, .4);
    EXPECT_DOUBLE_EQ(c.node_subtypes.storages.exfil_loss[0], 0);
}
TEST(RichardsMeshNodes, RealNodeAdoptionSettlesCompletedMeshWeatherReceiptsAndEt) {
    MeshLidRig rig;
    auto& c = rig.c;
    c.options.total_duration_ms = 3600000;
    c.options.ignore_snow_melt = true;
    runoff::SourceWaterDriver sources;
    ASSERT_EQ(sources.initialize(c, {}, {}), "");
    SurfaceOwnershipPreview preview;
    preview.mesh_weather_area = {1};
    CommonSourceStage stage;
    ASSERT_EQ(stage.initialize(rig.mesh, rig.surface, rig.options, rig.gw, sources, preview, true),
              "");
    rig.surface.rainfall[0] = .001;
    rig.surface.evap_rate[0] = 1e-6;
    c.nodes.lat_flow[0] = .01;
    ASSERT_EQ(stage.advance(0, .2), "");
    ASSERT_FALSE(rig.gw.pendingSourceReceipts(0).empty());
    const double before = rig.water();
    auto accepted =
        lidnode::acceptRichardsNodesForTier(c, rig.gw, rig.surface, 0, 0, .2, 0, rig.nodes);
    ASSERT_TRUE(accepted.error.empty()) << accepted.error;
    EXPECT_TRUE(rig.gw.pendingSourceReceipts(0).empty());
    EXPECT_NEAR(before + accepted.trial.reports[0].inflow - rig.water() - rig.gw.state().led_deep -
                    rig.gw.state().led_et,
                0, 1e-10);
    EXPECT_DOUBLE_EQ(rig.gw.sourceCompletedTime(0), .2);
    EXPECT_DOUBLE_EQ(stage.completedEnd(), .2);
    lidnode::finishStep(c);
    EXPECT_NEAR(c.nodes.lat_flow[0], .01, 1e-14);
    EXPECT_DOUBLE_EQ(c.node_subtypes.storages.exfil_loss[0], 0);
    EXPECT_EQ(rig.gw.nodeExchangeVolumes(), std::vector<double>(2, 0));
}
TEST(RichardsMeshCohorts, FastAndSlowOwnersFinishTheirOwnForcingAndLossesOnce) {
    MeshLidRig rig(2, false, GwClosure::CLOSED_FORM, 2, true);
    auto& c = rig.c;
    rig.gw.state().dt_cell = {.2, .4};
    rig.gw.assignTiers(.2, 2);
    c.nodes.lat_flow[0] = .01;
    c.nodes.lat_flow[2] = .02;
    const auto slow = c.node_subtypes.storages.lid_state[1];
    const double initial = rig.water();
    double in = 0, et = 0;
    for (int step = 0; step < 2; ++step) {
        auto a = lidnode::acceptRichardsNodesForTier(c, rig.gw, rig.surface, 0, step * .2,
                                                     (step + 1) * .2, 1e-6, {0});
        ASSERT_TRUE(a.error.empty()) << a.error;
        in += a.trial.reports[0].inflow;
        et += a.trial.reports[0].evaporation;
        EXPECT_NO_THROW(lidnode::finishRichardsNodes(c, step * .2, (step + 1) * .2, {0}));
        expectMeshStateUnchanged(slow, c.node_subtypes.storages.lid_state[1]);
        EXPECT_DOUBLE_EQ(c.nodes.lat_flow[2], .02);
        EXPECT_DOUBLE_EQ(c.node_subtypes.storages.evap_loss[1], 0);
        EXPECT_DOUBLE_EQ(rig.gw.cellCompletedTime(1), 0);
        EXPECT_THROW(lidnode::finishRichardsNodes(c, step * .2, (step + 1) * .2, {0}),
                     std::runtime_error);
    }
    auto b = lidnode::acceptRichardsNodesForTier(c, rig.gw, rig.surface, 1, 0, .4, 1e-6, {2});
    ASSERT_TRUE(b.error.empty()) << b.error;
    in += b.trial.reports[0].inflow;
    et += b.trial.reports[0].evaporation;
    const auto fast = c.node_subtypes.storages.lid_state[0];
    const double fast_loss = c.node_subtypes.storages.evap_loss[0];
    EXPECT_NO_THROW(lidnode::finishRichardsNodes(c, 0, .4, {2}));
    expectMeshStateUnchanged(fast, c.node_subtypes.storages.lid_state[0]);
    EXPECT_DOUBLE_EQ(c.node_subtypes.storages.evap_loss[0], fast_loss);
    EXPECT_DOUBLE_EQ(c.nodes.lat_flow[0], .01);
    EXPECT_NEAR(c.nodes.lat_flow[2], .02, 1e-14);
    EXPECT_EQ(rig.gw.tierFirings(), (std::vector<long>{2, 1}));
    EXPECT_NEAR(initial + in - et - rig.water() - rig.gw.state().led_deep - rig.gw.state().led_et,
                0, 1e-10);
    EXPECT_NEAR((c.node_subtypes.storages.evap_loss[0] + c.node_subtypes.storages.evap_loss[1]) *
                    .028316846592,
                et, 1e-14);
}
TEST(RichardsMeshCohorts, ExplicitFinishLeavesCurrentRichardsAndClassicalLidsUntouched) {
    MeshLidRig rig(3);
    auto& c = rig.c;
    auto& st = c.node_subtypes.storages;
    c.lid_names.add("Classical");
    c.lid_controls.names.push_back("Classical");
    c.lid_controls.lid_type.push_back("NODE");
    auto classical = c.lid_controls.node_layers[0];
    classical.front().flow.enabled = false;
    c.lid_controls.node_layers.push_back(classical);
    st.lid[2].control = 1;
    for (auto& lid : st.lid)
        lid.bottom = LidNodeBottom::Current;
    lidnode::initialize(c);
    ASSERT_TRUE(c.errors.empty());
    st.lid[0].bottom = LidNodeBottom::MeshAquifer;
    ASSERT_TRUE(st.lid_state[1].richards);
    ASSERT_FALSE(st.lid_state[2].richards);
    c.nodes.lat_flow[0] = .01;
    c.nodes.lat_flow[2] = .03;
    c.nodes.lat_flow[3] = .04;
    st.lid_state[1].captured_flow = .001;
    st.lid_state[2].captured_flow = .002;
    st.lid_state[1].evap_volume = .003;
    st.lid_state[2].evap_volume = .004;
    auto a = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 1e-6, {0});
    ASSERT_TRUE(a.error.empty()) << a.error;
    const auto before = c;
    EXPECT_NO_THROW(lidnode::finishRichardsNodes(c, 0, .2, {0}));
    for (int r : {1, 2}) {
        expectMeshStateUnchanged(before.node_subtypes.storages.lid_state[r], st.lid_state[r]);
        const int n = st.node_idx[r];
        EXPECT_DOUBLE_EQ(c.nodes.lat_flow[n], before.nodes.lat_flow[n]);
        EXPECT_DOUBLE_EQ(c.nodes.volume[n], before.nodes.volume[n]);
        EXPECT_DOUBLE_EQ(c.nodes.depth[n], before.nodes.depth[n]);
        EXPECT_DOUBLE_EQ(st.evap_loss[r], before.node_subtypes.storages.evap_loss[r]);
        EXPECT_DOUBLE_EQ(st.exfil_loss[r], before.node_subtypes.storages.exfil_loss[r]);
    }
}
TEST(RichardsMeshCohorts, InvalidFinishIntervalsAndOwnersLeaveEveryDraftUntouched) {
    MeshLidRig rig(2);
    auto& c = rig.c;
    auto a = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    ASSERT_TRUE(a.error.empty()) << a.error;
    const auto before = c;
    const auto hg = rig.gw.state().hg, hu = rig.gw.state().hu;
    for (const auto& owners : std::vector<std::vector<int>>{{}, {0, 0}, {0, 1}, {0, 999}}) {
        EXPECT_THROW(lidnode::finishRichardsNodes(c, 0, .2, owners), std::runtime_error);
        expectMeshRoutingUnchanged(before, c);
    }
    for (auto interval : std::vector<std::pair<double, double>>{
             {.1, .2}, {0, .1}, {0, 0}, {0, std::numeric_limits<double>::quiet_NaN()}}) {
        EXPECT_THROW(lidnode::finishRichardsNodes(c, interval.first, interval.second, rig.nodes),
                     std::runtime_error);
        expectMeshRoutingUnchanged(before, c);
    }
    EXPECT_EQ(rig.gw.state().hg, hg);
    EXPECT_EQ(rig.gw.state().hu, hu);
    EXPECT_NO_THROW(lidnode::finishRichardsNodes(c, 0, .2, {2, 0}));
}
TEST(RichardsMeshCohorts, ConnectedMeshPortsRequireJointFinishAndPayBothLayersOnce) {
    MeshLidRig rig(2);
    auto& c = rig.c;
    c.nodes.invert_elev[0] = -9;
    c.links.resize(1);
    c.link_names.add("P");
    c.links.node1[0] = 0;
    c.links.node2[0] = 2;
    c.links.offset1[0] = c.links.offset2[0] = 1;
    auto a = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    ASSERT_TRUE(a.error.empty()) << a.error;
    c.nodes.old_volume = c.nodes.volume; // as routing saves it after LID preparation
    const double initial = rig.water();
    lidnode::resetPorts(c);
    const double q = lidnode::exchangePorts(c, 0, 100, .2);
    ASSERT_GT(q, 0);
    const auto before = c;
    EXPECT_THROW(lidnode::finishRichardsNodes(c, 0, .2, {0}), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    // The port response spreads each end over its column's cells; the surface (mobile) shares
    // are left to the routing solve, which this rig does not run.
    const auto& sa = c.node_subtypes.storages.lid_state[0];
    const auto& sb = c.node_subtypes.storages.lid_state[1];
    const double ma = sa.mobile_delta, mb = sb.mobile_delta, wa = porousWater(sa),
                 wb = porousWater(sb);
    EXPECT_NO_THROW(lidnode::finishRichardsNodes(c, 0, .2, {2, 0}));
    EXPECT_NEAR(porousWater(sa), wa - (q * .2 + ma), 1e-12);
    EXPECT_NEAR(porousWater(sb), wb + (q * .2 - mb), 1e-12);
    EXPECT_NEAR(initial, rig.water() + (ma + mb) * .028316846592, 1e-10);
}
TEST(RichardsMeshCohorts, UnpreparedMismatchedOrWrongDurationPortEndpointsCannotBookWater) {
    MeshLidRig rig(2, false, GwClosure::CLOSED_FORM, 2, true);
    auto& c = rig.c;
    c.links.resize(1);
    c.link_names.add("P");
    c.links.node1[0] = 0;
    c.links.node2[0] = 2;
    c.links.offset1[0] = c.links.offset2[0] = 1;
    auto before = c;
    EXPECT_THROW(lidnode::exchangePorts(c, 0, 1, .2), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    rig.gw.state().dt_cell = {.2, .4};
    rig.gw.assignTiers(.2, 2);
    auto a = lidnode::acceptRichardsNodesForTier(c, rig.gw, rig.surface, 0, 0, .2, 0, {0});
    ASSERT_TRUE(a.error.empty()) << a.error;
    before = c;
    EXPECT_THROW(lidnode::exchangePorts(c, 0, 1, .2), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    auto b = lidnode::acceptRichardsNodesForTier(c, rig.gw, rig.surface, 1, 0, .4, 0, {2});
    ASSERT_TRUE(b.error.empty()) << b.error;
    before = c;
    EXPECT_THROW(lidnode::exchangePorts(c, 0, 1, .2), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    EXPECT_THROW(lidnode::finishStep(c), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    c.links.node2[0] = 1;
    before = c;
    EXPECT_THROW(lidnode::exchangePorts(c, 0, 1, .1), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    EXPECT_THROW(lidnode::exchangePorts(c, 0, std::numeric_limits<double>::quiet_NaN(), .2),
                 std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
}
TEST(RichardsMeshCohorts, PicardResetReplacesTrialsAndFinishUsesOnlyTheFinalSignedVolumes) {
    MeshLidRig rig(2);
    auto& c = rig.c;
    c.nodes.invert_elev[0] = -9;
    c.links.resize(1);
    c.link_names.add("P");
    c.links.node1[0] = 0;
    c.links.node2[0] = 2;
    c.links.offset1[0] = c.links.offset2[0] = 1;
    auto a = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    ASSERT_TRUE(a.error.empty()) << a.error;
    c.nodes.old_volume = c.nodes.volume; // as routing saves it after LID preparation
    const auto& sa = c.node_subtypes.storages.lid_state[0];
    const auto& sb = c.node_subtypes.storages.lid_state[1];
    const double wa = porousWater(sa), wb = porousWater(sb);
    lidnode::resetPorts(c);
    ASSERT_GT(lidnode::exchangePorts(c, 0, 1e-5, .2), 0);
    lidnode::resetPorts(c);
    const double q = lidnode::exchangePorts(c, 0, 2e-5, .2);
    ASSERT_GT(q, 0);
    const double ma = sa.mobile_delta, mb = sb.mobile_delta;
    EXPECT_NO_THROW(lidnode::finishRichardsNodes(c, 0, .2, rig.nodes));
    EXPECT_NEAR(porousWater(sa), wa - (q * .2 + ma), 1e-12);
    EXPECT_NEAR(porousWater(sb), wb + (q * .2 - mb), 1e-12);
}
TEST(RichardsMeshCohorts, LateBadPortDraftRollsBackTheWholeFinishAndCanRetry) {
    MeshLidRig rig(2);
    auto& c = rig.c;
    c.nodes.lat_flow[0] = .01;
    c.nodes.lat_flow[2] = .02;
    auto a = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 1e-6, rig.nodes);
    ASSERT_TRUE(a.error.empty()) << a.error;
    c.node_subtypes.storages.lid_state[0].port_delta[1] = 1e-5;
    c.node_subtypes.storages.lid_state[1].port_delta[1] = -100;
    const auto before = c;
    const auto hg = rig.gw.state().hg, hu = rig.gw.state().hu;
    EXPECT_THROW(lidnode::finishRichardsNodes(c, 0, .2, {2, 0}), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    EXPECT_EQ(rig.gw.state().hg, hg);
    EXPECT_EQ(rig.gw.state().hu, hu);
    c.node_subtypes.storages.lid_state[1].port_delta[1] = 0;
    EXPECT_NO_THROW(lidnode::finishRichardsNodes(c, 0, .2, rig.nodes));
    EXPECT_NEAR(c.nodes.lat_flow[0], .01, 1e-14);
    EXPECT_NEAR(c.nodes.lat_flow[2], .02, 1e-14);
    const auto done = c;
    EXPECT_THROW(lidnode::finishRichardsNodes(c, 0, .2, rig.nodes), std::runtime_error);
    expectMeshRoutingUnchanged(done, c);
}
TEST(RichardsMeshCohorts, GlobalRouterRefusesUnequalDueIntervalsBeforeAnyHydraulicMutation) {
    MeshLidRig rig(2, false, GwClosure::CLOSED_FORM, 2, true);
    auto& c = rig.c;
    Router router;
    router.init(c, RouteModel::DYNWAVE);
    auto before = c;
    EXPECT_THROW(router.step(c, .2), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    rig.gw.state().dt_cell = {.2, .4};
    rig.gw.assignTiers(.2, 2);
    auto a = lidnode::acceptRichardsNodesForTier(c, rig.gw, rig.surface, 0, 0, .2, 0, {0});
    ASSERT_TRUE(a.error.empty()) << a.error;
    auto b = lidnode::acceptRichardsNodesForTier(c, rig.gw, rig.surface, 1, 0, .4, 0, {2});
    ASSERT_TRUE(b.error.empty()) << b.error;
    before = c;
    EXPECT_THROW(router.step(c, .2), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    EXPECT_DOUBLE_EQ(rig.gw.cellCompletedTime(0), .2);
    EXPECT_DOUBLE_EQ(rig.gw.cellCompletedTime(1), .4);
}
TEST(RichardsMeshCohorts, GlobalRouterRequiresTheCurrentClockDurationAndQualifiedModel) {
    MeshLidRig rig;
    auto& c = rig.c;
    auto a = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, .2, 0, rig.nodes);
    ASSERT_TRUE(a.error.empty()) << a.error;
    Router dw;
    dw.init(c, RouteModel::DYNWAVE);
    c.current_time = .1;
    auto before = c;
    EXPECT_THROW(dw.step(c, .2), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    c.current_time = 0;
    before = c;
    EXPECT_THROW(dw.step(c, .1), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    for (auto model : {RouteModel::KINWAVE, RouteModel::STEADY, RouteModel::FV}) {
        Router other;
        other.init(c, model);
        before = c;
        EXPECT_THROW(other.step(c, .2), std::runtime_error);
        expectMeshRoutingUnchanged(before, c);
    }
}
TEST(RichardsMeshCohorts, EndpointRoundoffAtLongClocksDoesNotRejectTheActualRoutingDuration) {
    MeshLidRig rig;
    auto& c = rig.c;
    // Constant physical stores let the first accepted owner interval move to
    // a long simulation clock without unrelated vertical or bed transients.
    for (auto& cell : c.node_subtypes.storages.lid_state[0].cells)
        cell.conductivity = 0;
    c.lid_controls.node_layers[0].front().flow.max_step = 86400;
    rig.config.rows[0].Ks = 0;
    rig.config.node_beds[0].Kc = 0;
    std::vector<std::string> warnings;
    GwUnitFactors units;
    ASSERT_EQ(rig.gw.initialize(rig.mesh, rig.edges, rig.options, units, c.n_nodes(), rig.config,
                                warnings),
              "");
    auto first = lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, 0, 86400, 0, {0});
    ASSERT_TRUE(first.error.empty()) << first.error;
    lidnode::finishRichardsNodes(c, 0, 86400, {0});
    c.current_time = 86400;
    c.links.resize(1);
    c.link_names.add("P");
    c.links.node1[0] = 0;
    c.links.node2[0] = 1;
    c.links.offset1[0] = 1;
    const double end = c.current_time + .2;
    auto next =
        lidnode::acceptRichardsNodesAtFiring(c, rig.gw, rig.surface, c.current_time, end, 0, {0});
    ASSERT_TRUE(next.error.empty()) << next.error;
    EXPECT_NE(end - c.current_time, .2);
    EXPECT_TRUE(lidnode::validateRichardsRouting(c, .2));
    EXPECT_NO_THROW(lidnode::exchangePorts(c, 0, -.001, .2));
    const auto before = c;
    EXPECT_THROW(lidnode::validateRichardsRouting(c, .2001), std::runtime_error);
    EXPECT_THROW(lidnode::exchangePorts(c, 0, -.001, .2001), std::runtime_error);
    expectMeshRoutingUnchanged(before, c);
    EXPECT_NO_THROW(lidnode::finishRichardsNodes(c, c.current_time, end, {0}));
}
TEST(RichardsMeshCohorts, NativeDynamicWaveRoutesConnectedMeshNodesAndFinishesTheirPairedPorts) {
    const auto stem = (richardsArtifacts() / "mesh_richards_connected_cohort").string();
    std::ofstream f(stem + ".inp");
    f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2004\nEND_DATE 01/01/2004\nEND_TIME 00:01:00\nROUTING_STEP 1\nVARIABLE_STEP 0\nREPORT_STEP 00:00:10\nIGNORE_QUALITY YES\n"
      << "[STORAGE]\nS -10 2 1.6 FUNCTIONAL 0 0 100 0 0\nT -10 2 1.6 FUNCTIONAL 0 0 100 0 0\n[OUTFALLS]\nO -10 FIXED -7.5 NO\n"
      << "[CONDUITS]\nD S T 10 .013 .75 .75 0 0\nB T O 10 .013 .75 0 0 0\n[XSECTIONS]\nD CIRCULAR .1 0 0 0 1\nB CIRCULAR .1 0 0 0 1\n"
      << "[LID_CONTROLS]\nStack NODE\nStack SURFACE 6 .1\nStack MEDIA 12 .45 .2 .08 2 10 3\nStack AGGREGATE 6 .4 100\nStack BOTTOM 0 0\n[LID_NODES]\nS Stack 10\nT Stack 10\n"
      << "[LID_RICHARDS]\nStack OPTIONS 4 1e-7 1e-5 30\nStack 2 .03 2 1.6 .5 .0001\nStack 3 .03 2 1.6 .5 .0001\n";
    f.close();
    SWMMEngine engine;
    ASSERT_EQ(engine.open((stem + ".inp").c_str(), (stem + ".rpt").c_str(), nullptr), 0);
    ASSERT_EQ(engine.initialize(), 0);
    auto& c = engine.context();
    for (auto& lid : c.node_subtypes.storages.lid)
        lid.bottom = LidNodeBottom::MeshAquifer;
    MeshLidRig aquifer(2);
    aquifer.config.node_beds[1].node = 1;
    std::vector<std::string> warnings;
    GwUnitFactors units;
    ASSERT_EQ(aquifer.gw.initialize(aquifer.mesh, aquifer.edges, aquifer.options, units,
                                    c.n_nodes(), aquifer.config, warnings),
              "");
    aquifer.gw.assignTiers(.2, 1);
    Router router;
    router.init(c, RouteModel::DYNWAVE);
    bool exchanged = false;
    for (int step = 0; step < 4; ++step) {
        const double start = step * .2, end = (step + 1) * .2;
        auto a = lidnode::acceptRichardsNodesForTier(c, aquifer.gw, aquifer.surface, 0, start, end,
                                                     0, {1, 0});
        ASSERT_TRUE(a.error.empty()) << a.error;
        EXPECT_NEAR(a.balance, 0, 1e-10);
        const double held = c.node_subtypes.storages.lid_state[0].held_volume +
                            c.node_subtypes.storages.lid_state[1].held_volume;
        c.nodes.save_state();
        c.links.save_state();
        EXPECT_GT(router.step(c, .2), 0);
        double ports = 0;
        for (const auto& s : c.node_subtypes.storages.lid_state)
            for (const auto& p : s.quality_ports)
                ports += p.volume;
        exchanged = exchanged || std::abs(c.links.flow[0]) > 1e-10;
        const auto routed = c;
        EXPECT_THROW(lidnode::finishRichardsNodes(c, start, end, {0}), std::runtime_error);
        expectMeshRoutingUnchanged(routed, c);
        EXPECT_NO_THROW(lidnode::finishRichardsNodes(c, start, end, {1, 0}));
        EXPECT_NEAR(c.node_subtypes.storages.lid_state[0].held_volume +
                        c.node_subtypes.storages.lid_state[1].held_volume - held,
                    ports, 1e-10);
        for (const auto& s : c.node_subtypes.storages.lid_state) {
            EXPECT_FALSE(s.richards_mesh_pending_finish);
            EXPECT_FALSE(s.richards_mesh_routed);
        }
        EXPECT_DOUBLE_EQ(aquifer.gw.cellCompletedTime(0), end);
        c.current_time = end;
    }
    EXPECT_TRUE(exchanged);
    EXPECT_EQ(aquifer.gw.tierFirings(), std::vector<long>{4});
    EXPECT_EQ(engine.close(), 0);
}
namespace {
struct NativeWindowRig {
    SWMMEngine engine;
    MeshLidRig aquifer{2};
    Router router;
    /**
     * @brief Write/open a native routing fixture and bind two Richards nodes to a paired aquifer.
     *
     * Overwrites fixed mesh_richards_private_window.inp/.rpt under richardsArtifacts; tests must not
     * construct this artifact concurrently. Initializes engine, switches S/T bottoms to MeshAquifer,
     * disables Dunne flow, remaps the second bed to node1, assigns .4 s single-tier groundwater and
     * initializes DYNWAVE Router. Throws on engine or aquifer setup failure; no start/full-window
     * advance is performed. Members retain all dependencies.
     *
     * @param[in] mixed Add C Richards storage and K classic stack storage to the deck when true; only
     *     S/T are the mesh-aquifer cohort.
     * @param[in] closure Aquifer closure configured before reinitializing the owned aquifer against
     *     native node count.
     * @param[in] dynamic_slot Insert SURCHARGE_METHOD DYNAMIC_SLOT into the native deck when true.
     */
    NativeWindowRig(bool mixed = false, GwClosure closure = GwClosure::CLOSED_FORM,
                    bool dynamic_slot = false) {
        const auto stem = (richardsArtifacts() / "mesh_richards_private_window").string();
        std::ofstream f(stem + ".inp");
        f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2004\nEND_DATE 01/01/2004\nEND_TIME 00:01:00\nROUTING_STEP 1\nVARIABLE_STEP 0\nREPORT_STEP 00:00:10\nIGNORE_QUALITY YES\n"
          << (dynamic_slot ? "SURCHARGE_METHOD DYNAMIC_SLOT\n" : "")
          << "[STORAGE]\nS -10 2 1.6 FUNCTIONAL 0 0 100 0 0\nT -10 2 1.6 FUNCTIONAL 0 0 100 0 0\n";
        if (mixed)
            f << "C -10 2 1.6 FUNCTIONAL 0 0 100 0 0\nK -10 2 1.6 FUNCTIONAL 0 0 100 0 0\n";
        f << "[OUTFALLS]\nO -10 FIXED -7.5 NO\n[CONDUITS]\nD S T 10 .013 .75 .75 0 0\nB T O 10 .013 .75 0 0 0\n"
          << "[XSECTIONS]\nD CIRCULAR .1 0 0 0 1\nB CIRCULAR .1 0 0 0 1\n"
          << "[LID_CONTROLS]\nStack NODE\nStack SURFACE 6 .1\nStack MEDIA 12 .45 .2 .08 2 10 3\nStack AGGREGATE 6 .4 100\nStack BOTTOM 0 0\n";
        if (mixed)
            f << "Classic NODE\nClassic SURFACE 6 .1\nClassic MEDIA 12 .45 .2 .08 2 10 3\nClassic AGGREGATE 6 .4 100\nClassic BOTTOM 0 0\n";
        f << "[LID_NODES]\nS Stack 10\nT Stack 10\n";
        if (mixed)
            f << "C Stack 10\nK Classic 10\n";
        f << "[LID_RICHARDS]\nStack OPTIONS 4 1e-7 1e-5 30\nStack 2 .03 2 1.6 .5 .0001\nStack 3 .03 2 1.6 .5 .0001\n";
        f.close();
        if (engine.open((stem + ".inp").c_str(), (stem + ".rpt").c_str(), nullptr) ||
            engine.initialize())
            throw std::runtime_error("Native window fixture failed.");
        auto& c = engine.context();
        for (int r : {0, 1})
            c.node_subtypes.storages.lid[r].bottom = LidNodeBottom::MeshAquifer;
        aquifer.config.options.closure = closure;
        aquifer.config.options.dunne = false;
        aquifer.config.node_beds[1].node = 1;
        std::vector<std::string> warnings;
        GwUnitFactors units;
        if (auto e = aquifer.gw.initialize(aquifer.mesh, aquifer.edges, aquifer.options, units,
                                           c.n_nodes(), aquifer.config, warnings);
            !e.empty())
            throw std::runtime_error(e);
        aquifer.gw.assignTiers(.4, 1);
        router.init(c, RouteModel::DYNWAVE);
    }
    /**
     * @brief Route the owned two-node cohort through one private Richards/GW window.
     *
     * Uses tier0, tolerance1e-6 and explicit cohort order {1,0}. Mutates owned engine/router/GW/surface
     * according to production acceptance behavior; caller checks the returned diagnostic before
     * treating the window as committed.
     *
     * @param[in] start Accepted window start in elapsed seconds.
     * @param[in] end Window end in seconds, strictly after start.
     * @param[in] ends Compatible ordered native routing endpoints within the requested window,
     *     forwarded unchanged.
     * @return RichardsBedAcceptance from routeRichardsNodesForTierWindow, including diagnostic,
     *     substeps and balance.
     */
    RichardsBedAcceptance run(double start, double end, const std::vector<double>& ends) {
        return lidnode::routeRichardsNodesForTierWindow(engine.context(), router, aquifer.gw,
                                                        aquifer.surface, 0, start, end, ends, 1e-6,
                                                        {1, 0});
    }
};
}
namespace {
/**
 * @brief Compare selected native groundwater hydraulic and accepted-bed scheduling state.
 *
 * Checks water-table/unsaturated/theta arrays, water/exchange accumulators, deep/ET ledgers,
 * cumulative Richards bed transfers, tier firing counts and completed times for a.state().n_cells.
 * Does not assert cell-count equality or compare every solver field; no mutation occurs.
 *
 * @param[in] a Reference initialized solver.
 * @param[in] b Candidate with matching accessible cell count and completion-time storage.
 */
void expectNativeGwUnchanged(const SubsurfaceSolver& a, const SubsurfaceSolver& b) {
    const auto& x = a.state();
    const auto& y = b.state();
    EXPECT_EQ(x.hg, y.hg);
    EXPECT_EQ(x.hu, y.hu);
    EXPECT_EQ(x.theta_sigma, y.theta_sigma);
    EXPECT_EQ(x.nacc, y.nacc);
    EXPECT_EQ(x.lacc, y.lacc);
    EXPECT_EQ(x.eacc_L, y.eacc_L);
    EXPECT_EQ(x.eacc_R, y.eacc_R);
    EXPECT_EQ(x.xacc_from_surface, y.xacc_from_surface);
    EXPECT_EQ(x.xacc_to_surface, y.xacc_to_surface);
    EXPECT_DOUBLE_EQ(x.led_deep, y.led_deep);
    EXPECT_DOUBLE_EQ(x.led_et, y.led_et);
    EXPECT_EQ(a.richardsBedDownCumulative(), b.richardsBedDownCumulative());
    EXPECT_EQ(a.richardsBedUpCumulative(), b.richardsBedUpCumulative());
    EXPECT_EQ(a.tierFirings(), b.tierFirings());
    for (int i = 0; i < x.n_cells; ++i)
        EXPECT_DOUBLE_EQ(a.cellCompletedTime(i), b.cellCompletedTime(i));
}
}
TEST(RichardsNativeWindow, ConnectedPortsFeedTheNextColumnStepAndSettleTheBedOnce) {
    for (auto closure : {GwClosure::CLOSED_FORM, GwClosure::ENSLAVED, GwClosure::SIGMA}) {
        NativeWindowRig rig(false, closure);
        auto& c = rig.engine.context();
        c.nodes.lat_flow[0] = .01;
        auto a = rig.run(0, .4, {.1, .2, .3, .4});
        ASSERT_TRUE(a.error.empty()) << a.error;
        ASSERT_EQ(a.steps.size(), 4u);
        EXPECT_NEAR(a.balance, 0, 1e-10);
        EXPECT_NE(a.routing_volume, 0);
        EXPECT_LT(c.links.flow[1], 0);
        EXPECT_TRUE(rig.router.lastStepConverged());
        EXPECT_EQ(rig.aquifer.gw.tierFirings(), std::vector<long>{1});
        EXPECT_DOUBLE_EQ(rig.aquifer.gw.cellCompletedTime(0), .4);
        EXPECT_DOUBLE_EQ(c.current_time, .4);
        EXPECT_DOUBLE_EQ(c.elapsed_ms, 400);
        EXPECT_DOUBLE_EQ(c.old_elapsed_ms, 300);
        for (int r : {0, 1}) {
            const auto& state = c.node_subtypes.storages.lid_state[r];
            EXPECT_FALSE(state.richards_mesh_pending_finish);
            EXPECT_FALSE(state.richards_mesh_routed);
            EXPECT_DOUBLE_EQ(state.richards_completed_time, .4);
            EXPECT_DOUBLE_EQ(state.captured_flow, 0);
            for (double d : state.port_delta)
                EXPECT_DOUBLE_EQ(d, 0);
        }
        EXPECT_NEAR(c.nodes.lat_flow[0], .01, 1e-14);
        EXPECT_NEAR(c.node_subtypes.storages.lid_state[0].treated_volume, .004, 1e-12);
        EXPECT_EQ(rig.aquifer.gw.nodeExchangeVolumes(), std::vector<double>(c.n_nodes(), 0));
        auto replay = rig.run(0, .4, {.2, .4});
        EXPECT_FALSE(replay.error.empty());
    }
}
TEST(RichardsNativeWindow, MixedCurrentAndClassicalRowsPrepareAndFinishEachShortStepOnce) {
    NativeWindowRig rig(true);
    auto& c = rig.engine.context();
    auto expected = c;
    for (int n : {2, 3}) {
        c.nodes.lat_flow[n] = .02;
        expected.nodes.lat_flow[n] = .02;
    }
    // Independent Current/classical rows have no links. Their normal standalone
    // preparation/finish is the reference for the same four short intervals.
    for (int r : {0, 1})
        expected.node_subtypes.storages.lid[r].bottom = LidNodeBottom::Current;
    for (int k = 0; k < 4; ++k) {
        lidnode::prepareStep(expected, .1, 1e-6);
        lidnode::resetPorts(expected);
        lidnode::finishStep(expected);
        expected.current_time = (k + 1) * .1;
    }
    auto a = rig.run(0, .4, {.1, .2, .3, .4});
    ASSERT_TRUE(a.error.empty()) << a.error;
    for (int r : {2, 3}) {
        EXPECT_NEAR(c.node_subtypes.storages.lid_state[r].held_volume,
                    expected.node_subtypes.storages.lid_state[r].held_volume, 1e-10);
        EXPECT_NEAR(c.node_subtypes.storages.lid_state[r].treated_volume, .008, 1e-12);
        EXPECT_NEAR(c.node_subtypes.storages.evap_loss[r],
                    expected.node_subtypes.storages.evap_loss[r], 1e-12);
        EXPECT_NEAR(c.nodes.lat_flow[r], .02, 1e-14);
    }
    EXPECT_TRUE(c.node_subtypes.storages.lid_state[2].richards);
    EXPECT_FALSE(c.node_subtypes.storages.lid_state[3].richards);
}
TEST(RichardsNativeWindow,
     LateGroundwaterFailureDiscardsNativeHistoryAndRetryMatchesCleanContinuation) {
    NativeWindowRig rig(false, GwClosure::CLOSED_FORM, true);
    rig.router.dwSolver().dpsStateMut().P[0] = .5;
    ASSERT_TRUE(rig.run(0, .4, {.2, .4}).error.empty());
    auto& c = rig.engine.context();
    auto reference = c;
    auto gw = rig.aquifer.gw;
    auto surface = rig.aquifer.surface;
    auto router = rig.router.privateDynamicWaveWindow();
    // Late physical-cell overflow: column and native routing stages succeed,
    // but an unaccounted saturated link receipt cannot settle with Dunne off.
    rig.aquifer.gw.bookLinkSeepage(0, 10);
    const auto bad = rig.aquifer.gw;
    const auto before = c;
    auto failed = rig.run(.4, .8, {.5, .6, .7, .8});
    ASSERT_FALSE(failed.error.empty());
    EXPECT_NE(failed.error.find("balance"), std::string::npos) << failed.error;
    expectMeshRoutingUnchanged(before, c);
    EXPECT_DOUBLE_EQ(c.current_time, .4);
    EXPECT_DOUBLE_EQ(c.elapsed_ms, before.elapsed_ms);
    expectNativeGwUnchanged(bad, rig.aquifer.gw);
    rig.aquifer.gw = gw;
    auto clean = lidnode::routeRichardsNodesForTierWindow(reference, *router, gw, surface, 0, .4,
                                                          .8, {.5, .6, .7, .8}, 1e-6, {0, 1});
    auto retry = rig.run(.4, .8, {.5, .6, .7, .8});
    ASSERT_TRUE(clean.error.empty()) << clean.error;
    ASSERT_TRUE(retry.error.empty()) << retry.error;
    expectMeshRoutingUnchanged(reference, c);
    expectNativeGwUnchanged(gw, rig.aquifer.gw);
    EXPECT_EQ(rig.router.dwSolver().dpsState().P, router->dwSolver().dpsState().P);
}
TEST(RichardsNativeWindow, NonconvergenceLeavesAllOwnersUnchangedBeforeRetry) {
    NativeWindowRig rig(true);
    auto& c = rig.engine.context();
    c.nodes.lat_flow[2] = -.1;
    rig.router.dwSolver().head_tol = 1e-12;
    rig.router.dwSolver().max_trials = 1;
    auto before = c;
    auto snap = aquiferSnapshot(rig.aquifer.gw);
    auto failed = rig.run(0, .4, {.2, .4});
    ASSERT_FALSE(failed.error.empty());
    EXPECT_NE(failed.error.find("converge"), std::string::npos) << failed.error;
    expectMeshRoutingUnchanged(before, c);
    EXPECT_EQ(aquiferSnapshot(rig.aquifer.gw), snap);
    rig.router.dwSolver().max_trials = 30;
    auto retry = rig.run(0, .4, {.2, .4});
    EXPECT_TRUE(retry.error.empty()) << retry.error;
}
TEST(RichardsNativeWindow, OtherGroundwaterTiersRetainTheirPhysicalClocksAndPendingClaims) {
    MeshLidRig rig(1, false, GwClosure::CLOSED_FORM, 2);
    auto& c = rig.c;
    Router router;
    router.init(c, RouteModel::DYNWAVE);
    rig.gw.state().dt_cell = {.4, .8};
    rig.gw.assignTiers(.4, 2);
    rig.gw.bookLinkSeepage(1, .001);
    const double head = rig.gw.state().hg[1], pending = rig.gw.state().lacc[1];
    auto a = lidnode::routeRichardsNodesForTierWindow(c, router, rig.gw, rig.surface, 0, 0, .4,
                                                      {.1, .2, .3, .4}, 0, {0});
    ASSERT_TRUE(a.error.empty()) << a.error;
    EXPECT_EQ(rig.gw.tierFirings(), (std::vector<long>{1, 0}));
    EXPECT_DOUBLE_EQ(rig.gw.cellCompletedTime(1), 0);
    EXPECT_DOUBLE_EQ(rig.gw.state().hg[1], head);
    EXPECT_DOUBLE_EQ(rig.gw.state().lacc[1], pending);
}
TEST(RichardsNativeWindow, OneStepMatchesExistingAcceptedNativeRoutingAndFinish) {
    NativeWindowRig rig;
    auto& c = rig.engine.context();
    c.nodes.lat_flow[0] = .01;
    auto reference = c;
    auto gw = rig.aquifer.gw;
    auto surface = rig.aquifer.surface;
    auto router = rig.router.privateDynamicWaveWindow();
    auto accepted =
        lidnode::acceptRichardsNodesForTier(reference, gw, surface, 0, 0, .2, 1e-6, {0, 1});
    ASSERT_TRUE(accepted.error.empty()) << accepted.error;
    reference.save_lat_qual_state();
    reference.save_hyd_state();
    router->step(reference, .2, 1e-6);
    lidnode::finishStep(reference);
    reference.current_time = .2;
    auto a = rig.run(0, .2, {.2});
    ASSERT_TRUE(a.error.empty()) << a.error;
    expectMeshRoutingUnchanged(reference, c);
    expectNativeGwUnchanged(gw, rig.aquifer.gw);
    EXPECT_EQ(a.trial.receipts.size(), accepted.trial.receipts.size());
}
TEST(RichardsNativeWindow, ShorterNativeIntervalsRefineConnectedColumnPortWater) {
    std::vector<std::vector<double>> states;
    for (int steps : {4, 8, 16}) {
        NativeWindowRig rig;
        auto& c = rig.engine.context();
        c.nodes.lat_flow[0] = .01;
        std::vector<double> ends;
        for (int k = 1; k <= steps; ++k)
            ends.push_back(.4 * k / steps);
        ends.back() = .4;
        auto a = rig.run(0, .4, ends);
        ASSERT_TRUE(a.error.empty()) << a.error;
        EXPECT_NEAR(a.balance, 0, 1e-10);
        std::vector<double> water;
        for (int r : {0, 1})
            for (double v : c.node_subtypes.storages.lid_state[r].richards_water)
                water.push_back(v);
        states.push_back(std::move(water));
        EXPECT_EQ(rig.aquifer.gw.tierFirings(), std::vector<long>{1});
    }
    double coarse = 0, fine = 0;
    for (std::size_t k = 0; k < states[0].size(); ++k) {
        coarse += std::abs(states[0][k] - states[1][k]);
        fine += std::abs(states[1][k] - states[2][k]);
    }
    EXPECT_GT(coarse, 1e-12);
    EXPECT_LT(fine, coarse);
    RecordProperty("coarse_difference_ft3", coarse);
    RecordProperty("fine_difference_ft3", fine);
}
TEST(RichardsNativeWindow, GrossPortTrafficCannotRenewOriginalBedAllowancesThroughNetCancellation) {
    for (bool upward : {false, true}) {
        MeshLidRig rig;
        auto c = lidnode::detail::column(rig.c, 0, .6, 0, true);
        double donor = 0;
        for (std::size_t k = 1; k < c.water.size(); ++k)
            donor += c.water[k] - c.cells[k].material.theta_r * c.cells[k].volume;
        const double receiver = 10 - c.water.back();
        const auto& cell = c.cells.back();
        const double head =
            cell.z + richards::pressure(cell.material, cell.theta_s, c.water.back() / cell.volume);
        // Opposite small head offsets exercise both directional allowances.
        const double invert =
            rig.gw.state().z_bed[0] + rig.gw.state().hg[0] - head + (upward ? -.001 : .001);
        RichardsBedStepper stepper;
        // Concurrent external replacement leaves net column water unchanged,
        // but still consumes the original donor or bottom receiving allowance.
        stepper.route = [&](double a, double, const auto&, const auto&, auto&,
                            auto& claims) -> std::string {
            if (a == 0)
                claims[0] = upward ? std::make_pair(receiver, receiver) : std::make_pair(donor, 0.);
            return {};
        };
        RichardsBedOwner owner{0, &c, invert, 1, std::vector<double>(c.water.size(), 10)};
        auto a = acceptRichardsBedsForTierAcrossSteps(rig.gw, rig.surface, 0, 0, .6, {.2, .4, .6},
                                                      {owner}, &stepper);
        ASSERT_TRUE(a.error.empty()) << a.error;
        ASSERT_EQ(a.steps.size(), 3u);
        EXPECT_GT(
            upward ? a.steps[0].receipts[0].accepted_up : a.steps[0].receipts[0].accepted_down, 0);
        for (int k : {1, 2})
            EXPECT_DOUBLE_EQ(upward ? a.steps[k].receipts[0].accepted_up
                                    : a.steps[k].receipts[0].accepted_down,
                             0);
        EXPECT_DOUBLE_EQ(a.routing_volume, 0);
        EXPECT_NEAR(a.balance, 0, 1e-10);
    }
}
TEST(RichardsNativeWindow,
     RefusesIncompleteOwnersBadEndpointsAndUnsupportedProfilesWithoutMutation) {
    NativeWindowRig rig;
    auto& c = rig.engine.context();
    const auto before = c;
    const auto snap = aquiferSnapshot(rig.aquifer.gw);
    for (auto ends : {std::vector<double>{.2}, std::vector<double>{.2, .2, .4},
                      std::vector<double>{.3, .2, .4}}) {
        EXPECT_FALSE(rig.run(0, .4, ends).error.empty());
        expectMeshRoutingUnchanged(before, c);
    }
    EXPECT_FALSE(lidnode::routeRichardsNodesForTierWindow(
                     c, rig.router, rig.aquifer.gw, rig.aquifer.surface, 0, 0, .4, {.2, .4}, 0, {0})
                     .error.empty());
    c.options.water_age = true;
    auto unsupported = c;
    EXPECT_FALSE(rig.run(0, .4, {.2, .4}).error.empty());
    expectMeshRoutingUnchanged(unsupported, c);
    c.options.water_age = false;
    c.links.type[0] = LinkType::ORIFICE;
    unsupported = c;
    EXPECT_FALSE(rig.run(0, .4, {.2, .4}).error.empty());
    expectMeshRoutingUnchanged(unsupported, c);
    EXPECT_EQ(aquiferSnapshot(rig.aquifer.gw), snap);
}

#endif
TEST(LidNodes, RichardsHydrostaticPortsHaveOneDonorBudgetAcrossTrials) {
    auto c = richardsModel();
    c.nodes.init_depth[0] = c.nodes.depth[0] = 2;
    lidnode::initialize(c);
    c.links.resize(1);
    c.links.node1[0] = 0;
    c.links.node2[0] = 1;
    c.links.offset1[0] = 1;
    auto& s = c.node_subtypes.storages.lid_state[0];
    c.nodes.old_volume[0] = c.nodes.volume[0];
    const int i = lidnode::portCell(s, 1);
    ASSERT_GT(i, 0);
    EXPECT_NEAR(lidnode::portDepth(c, 0, 1), 2, 1.e-10);
    lidnode::resetPorts(c);
    const double q = lidnode::exchangePorts(c, 0, 100, 10);
    EXPECT_GT(q, 0);
    EXPECT_LT(q, .01);
    EXPECT_NEAR(lidnode::exchangePorts(c, 0, 100, 10), 0, 1.e-12);
    const double delta = s.port_delta[i];
    lidnode::resetPorts(c);
    EXPECT_NEAR(lidnode::exchangePorts(c, 0, 100, 10), q, 1.e-12);
    EXPECT_DOUBLE_EQ(s.port_delta[i], delta);
    const double before = s.held_volume;
    lidnode::finishStep(c);
    EXPECT_NEAR(before - s.held_volume, q * 10, 1.e-12);
    // A higher external head recharges this same porous cell.
    c.nodes.depth[1] = 3;
    lidnode::resetPorts(c);
    const double recharge = lidnode::exchangePorts(c, 0, -100, 10);
    EXPECT_LT(recharge, 0);
    EXPECT_NEAR(lidnode::exchangePorts(c, 0, -100, 10), 0, 1.e-12);
}
TEST(LidNodes, RichardsUnderdrainDrainsAtTheColumnRateForAnyRoutingStep) {
    // Issue #243: a held underdrain port took at most one cell's water per routing step, so
    // drainage scaled with 1/ROUTING_STEP and ignored conductivity. The held port now takes
    // the column's own seepage-face response over each step.
    const auto drained = [](int step, double media_ks) {
        const auto stem = (richardsArtifacts() / ("issue243_underdrain_dt" + std::to_string(step) +
                                                  "_ks" + std::to_string(int(media_ks))))
                              .string();
        std::ofstream f(stem + ".inp");
        f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nLINK_OFFSETS ELEVATION\n"
          << "START_DATE 06/01/2024\nEND_DATE 06/01/2024\nEND_TIME 00:10:00\n"
          << "REPORT_STEP 00:01:00\nROUTING_STEP " << step << "\nVARIABLE_STEP 0\nTHREADS 1\n"
          << "[LID_CONTROLS]\nRoof NODE\nRoof SURFACE 25 .8\nRoof MEDIA 100 .45 .3 .1 " << media_ks
          << " 10 60\nRoof AGGREGATE 25 .4 2000\nRoof BOTTOM 0 0\n"
          << "[LID_RICHARDS]\nRoof OPTIONS 8 1e-6 1e-4 30\nRoof 2 .05 12 2 .5 1e-4\n"
          << "Roof 3 .02 30 2.5 .5 1e-4\n[LID_NODES]\nGR Roof 100\n"
          << "[LID_NODE_OUTLETS]\nDrain 3 BOTTOM\n[STORAGE]\nGR 10 .15 0 FUNCTIONAL 0 0 1000 0 0\n"
          << "[OUTFALLS]\nOUT 0 FREE NO\n[ORIFICES]\nDrain GR OUT BOTTOM 10 .65 NO 0\n"
          << "[XSECTIONS]\nDrain CIRCULAR .3 0 0 0\n";
        f.close();
        SWMMEngine e;
        if (e.open((stem + ".inp").c_str(), (stem + ".rpt").c_str(), nullptr) || e.initialize() ||
            e.start(0)) {
            ADD_FAILURE() << "cannot start " << stem;
            return 0.;
        }
        const auto& c = e.context();
        const int gr = c.node_names.find("GR");
        const double before = c.nodes.volume[gr] + lidnode::heldVolume(c, gr);
        double t = 0;
        do
            if (e.step(&t)) {
                ADD_FAILURE() << "step failed at " << t << " days in " << stem;
                return 0.;
            }
        while (t > 0);
        const double after = c.nodes.volume[gr] + lidnode::heldVolume(c, gr);
        EXPECT_EQ(e.end(), 0);
        const auto& b = c.mass_balance;
        EXPECT_NEAR(b.routing_init_storage + b.routing_external,
                    b.routing_final_storage + b.routing_outflow + b.routing_flooding +
                        b.routing_evap_loss + b.routing_seep_loss,
                    .005 * b.routing_init_storage);
        e.close();
        return before - after;
    };
    const double coarse = drained(20, 150), fine = drained(5, 150), tight = drained(20, 75);
    EXPECT_GT(coarse, 0);
    EXPECT_NEAR(fine / coarse, 1, .05);
    EXPECT_LT(tight, .9 * coarse);
}
TEST(LidNodes, RichardsFailureDoesNotConsumeLateralWaterOrQuality) {
    auto c = richardsModel();
    lidnode::initialize(c);
    auto& s = c.node_subtypes.storages.lid_state[0];
    c.nodes.lat_flow[0] = .1;
    s.treated_volume = 15;
    s.quality_transfers.push_back({1, 2, .5});
    const auto water = s.richards_water;
    const double mobile = c.nodes.volume[0];
    c.lid_controls.node_layers[0][1].retention.specific_storage = 0;
    EXPECT_THROW(lidnode::prepareStep(c, 10, 0), std::runtime_error);
    EXPECT_EQ(s.richards_water, water);
    EXPECT_DOUBLE_EQ(c.nodes.volume[0], mobile);
    EXPECT_DOUBLE_EQ(c.nodes.lat_flow[0], .1);
    EXPECT_DOUBLE_EQ(s.treated_volume, 15);
    ASSERT_EQ(s.quality_transfers.size(), 1u);
    EXPECT_DOUBLE_EQ(s.quality_transfers[0].volume, .5);
}
TEST(LidNodes, RichardsInpRoundTripAndMissingRetentionValidation) {
    auto c = richardsModel();
    lidnode::sync(c, 0);
    const auto path = (richardsArtifacts() / "richards_roundtrip.inp").string();
    ASSERT_EQ(inp_writer::writeInpFile(c, path), 0);
    SimulationContext reread;
    DefaultInputPlugin plugin;
    ASSERT_EQ(plugin.read(path, reread), 0);
    input::resolve_cross_references(reread);
    ASSERT_TRUE(reread.errors.empty()) << reread.errors.front();
    const auto& stack = reread.lid_controls.node_layers[0];
    EXPECT_TRUE(stack.front().flow.enabled);
    EXPECT_EQ(stack.front().flow.cells_per_layer, 4);
    EXPECT_DOUBLE_EQ(stack[1].retention.alpha, 2);
    EXPECT_DOUBLE_EQ(stack[2].retention.specific_storage, 1.e-4);
    reread.lid_controls.node_layers[0][2].retention.alpha = 0;
    EXPECT_FALSE(lidnode::validateStack(reread.lid_controls.node_layers[0]).empty());
}
TEST(LidNodes, RichardsAtomicApiKeepsMaterialAndGeometryOnInvalidEdit) {
    SWMMEngine e;
    e.context() = richardsModel();
    e.context().state = EngineState::OPENED;
    const auto h = reinterpret_cast<SWMM_Engine>(&e);
    SWMM_LidNodeLayer layers[4];
    SWMM_LidRichardsMaterial material[4];
    SWMM_LidRichardsOptions options;
    ASSERT_EQ(swmm_lid_richards_options_get(h, 0, &options), 0);
    for (int i = 0; i < 4; ++i) {
        ASSERT_EQ(swmm_lid_node_layer_get(h, 0, i, &layers[i]), 0);
        ASSERT_EQ(swmm_lid_richards_material_get(h, 0, i, &material[i]), 0);
    }
    layers[1].params[0] = 24;
    material[1].specific_storage = 0;
    EXPECT_NE(swmm_lid_node_configure_flow(h, 0, layers, 4, nullptr, 0, &options, material), 0);
    EXPECT_DOUBLE_EQ(e.context().nodes.full_depth[0], 2);
    material[1].specific_storage = 1.e-4;
    ASSERT_EQ(swmm_lid_node_configure_flow(h, 0, layers, 4, nullptr, 0, &options, material), 0);
    EXPECT_DOUBLE_EQ(e.context().nodes.full_depth[0], 3);
    layers[1].params[0] = 12;
    ASSERT_EQ(swmm_lid_node_layers_set(h, 0, layers, 4), 0);
    EXPECT_TRUE(e.context().lid_controls.node_layers[0].front().flow.enabled);
    EXPECT_DOUBLE_EQ(e.context().lid_controls.node_layers[0][1].retention.alpha, 2);
}
TEST(LidNodes, RichardsInactiveMaterialsPersistAndUnsupportedTransportFails) {
    auto c = richardsModel();
    c.lid_controls.node_layers[0].front().flow.enabled = false;
    const auto path = (richardsArtifacts() / "inactive_richards.inp").string();
    ASSERT_EQ(inp_writer::writeInpFile(c, path), 0);
    SimulationContext restored;
    DefaultInputPlugin plugin;
    ASSERT_EQ(plugin.read(path, restored), 0);
    input::resolve_cross_references(restored);
    ASSERT_TRUE(restored.errors.empty());
    EXPECT_FALSE(restored.lid_controls.node_layers[0].front().flow.enabled);
    EXPECT_DOUBLE_EQ(restored.lid_controls.node_layers[0][1].retention.alpha, 2);
    for (int option = 0; option < 3; ++option) {
        auto unsupported = richardsModel();
        if (option == 0)
            unsupported.options.water_age = true;
        if (option == 1)
            unsupported.options.heat_transport = true;
        if (option == 2)
            unsupported.reactions.configured = true;
        lidnode::validate(unsupported);
        ASSERT_FALSE(unsupported.errors.empty());
        EXPECT_NE(unsupported.errors.back().find("porous-cell transport"), std::string::npos);
    }
}
TEST(LidNodes, RichardsPhysicalStateIsConsistentAcrossInputUnits) {
    auto us = richardsModel(), si = us;
    si.options.flow_units = FlowUnits::CMS;
    // Functional storage evaluates project depth and divides by SWMM's
    // deliberately rounded VOLUME factor. Compare identical internal curves,
    // rather than exact ft2->m2 areas with slightly different internal volumes.
    si.node_subtypes.storages.c[0] *= ucf::Ucf[ucf::VOLUME][1] / ucf::Ucf[ucf::LENGTH][1];
    for (auto& layer : si.lid_controls.node_layers[0]) {
        if (layer.kind != LidNodeLayerKind::Bottom)
            layer.params[0] *= 25.4;
        if (layer.kind == LidNodeLayerKind::Media) {
            layer.params[4] *= 25.4;
            layer.params[6] *= 25.4;
        }
        if (layer.kind == LidNodeLayerKind::Aggregate)
            layer.params[2] *= 25.4;
    }
    EXPECT_NEAR(node::getVolume(us.nodes, 0, 2, &us.tables, 0, &us.node_subtypes),
                node::getVolume(si.nodes, 0, 2, &si.tables, 1, &si.node_subtypes), 1.e-12);
    for (auto* c : {&us, &si}) {
        c->nodes.init_depth[0] = c->nodes.depth[0] = 2;
        lidnode::initialize(*c);
    }
    EXPECT_NEAR(lidnode::heldVolume(us, 0), lidnode::heldVolume(si, 0), 1.e-12);
    for (std::size_t cell = 1; cell < us.node_subtypes.storages.lid_state[0].cells.size(); ++cell)
        EXPECT_NEAR(us.node_subtypes.storages.lid_state[0].richards_pressure[cell],
                    si.node_subtypes.storages.lid_state[0].richards_pressure[cell], 1.e-10);
}
TEST(LidNodes, RichardsV11RestartRestoresCompleteStorageAndRejectsChangedMaterial) {
    auto c = richardsModel();
    lidnode::initialize(c);
    c.nodes.lat_flow[0] = .1;
    lidnode::prepareStep(c, 15, 0);
    lidnode::resetPorts(c);
    lidnode::finishStep(c);
    const auto path = (richardsArtifacts() / "richards_restart.hsf").string();
    std::unique_ptr<HotStartFile> hs(HotStartManager::save(c, path));
    ASSERT_TRUE(hs);
    EXPECT_EQ(hs->header.version, 11u);
    hs.reset(HotStartManager::open(path));
    ASSERT_TRUE(hs);
    auto restored = richardsModel();
    lidnode::initialize(restored);
    ASSERT_EQ(HotStartManager::apply(*hs, restored), 0);
    EXPECT_EQ(restored.node_subtypes.storages.lid_state[0].richards_water,
              c.node_subtypes.storages.lid_state[0].richards_water);
    for (auto* ctx : {&c, &restored}) {
        ctx->nodes.lat_flow[0] = .05;
        lidnode::prepareStep(*ctx, 15, 0);
        lidnode::resetPorts(*ctx);
        lidnode::finishStep(*ctx);
    }
    EXPECT_EQ(restored.node_subtypes.storages.lid_state[0].richards_water,
              c.node_subtypes.storages.lid_state[0].richards_water);
    EXPECT_DOUBLE_EQ(restored.nodes.volume[0], c.nodes.volume[0]);
    restored.lid_controls.node_layers[0][1].retention.alpha = 3;
    EXPECT_GT(HotStartManager::apply(*hs, restored), 0);
}
#ifdef LID_TEST_GEOPACKAGE
TEST(LidNodes, RichardsGeoPackageRetainsSolverAndPorousLaws) {
    auto c = richardsModel();
    c.lid_controls.surface.resize(1);
    c.lid_controls.soil.resize(1);
    c.lid_controls.storage.resize(1);
    c.lid_controls.pavement.resize(1);
    c.lid_controls.drain.resize(1);
    c.lid_controls.drainmat.resize(1);
    c.lid_controls.removals.resize(1);
    const auto path = (richardsArtifacts() / "richards_roundtrip.gpkg").string();
    ASSERT_EQ(gpkg::write_to_file(path, c, "richards"), 0);
    SimulationContext restored;
    ASSERT_EQ(gpkg::read_from_file(path, restored, "richards"), 0);
    EXPECT_TRUE(restored.lid_controls.node_layers[0].front().flow.enabled);
    EXPECT_EQ(restored.lid_controls.node_layers[0].front().flow.cells_per_layer, 4);
    EXPECT_DOUBLE_EQ(restored.lid_controls.node_layers[0][2].retention.n, 1.6);
}
#endif
TEST(LidNodes, RichardsRoutedBackwaterSupplySeepageAndQualityConserve) {
    for (const bool backwater : {false, true})
        for (const bool conduit : {false, true}) {
            const auto stem = (richardsArtifacts() /
                               (std::string(backwater ? "richards_backwater" : "richards_drain") +
                                (conduit ? "_pipe" : "")))
                                  .string();
            SCOPED_TRACE(stem);
            std::ofstream f(stem + ".inp");
            f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2004\nEND_DATE 01/01/2004\nEND_TIME 00:05:00\nROUTING_STEP 00:00:01\nVARIABLE_STEP 0\nREPORT_STEP 00:01:00\n"
              << "[STORAGE]\nS 0 2 0 FUNCTIONAL 0 0 100 0 0\n[OUTFALLS]\nO 0 "
              << (backwater ? "FIXED 2.5" : "FREE") << " NO\n"
              << (conduit ? "[CONDUITS]\nD S O 10 .013 .75 0 0 0\n"
                          : "[ORIFICES]\nD S O SIDE .75 .6 NO 0\n")
              << "[XSECTIONS]\nD CIRCULAR .1 0 0 0\n[DWF]\nS FLOW .05\nS TSS 10\n[POLLUTANTS]\nTSS MG/L 0 0 0 0 NO * 0 10\n"
              << "[LID_CONTROLS]\nStack NODE\nStack SURFACE 6 .1\nStack MEDIA 12 .45 .2 .08 2 10 3\nStack AGGREGATE 6 .4 100\nStack BOTTOM .5 0\n"
              << "[LID_NODES]\nS Stack 10\n[LID_RICHARDS]\nStack OPTIONS 4 1e-7 1e-5 30\nStack 2 .03 2 1.6 .5 .0001\nStack 3 .03 2 1.6 .5 .0001\n";
            f.close();
            SWMMEngine e;
            ASSERT_EQ(e.open((stem + ".inp").c_str(), (stem + ".rpt").c_str(), nullptr), 0);
            ASSERT_EQ(e.initialize(), 0);
            ASSERT_EQ(e.start(0), 0);
            double t = 0;
            do {
                ASSERT_EQ(e.step(&t), 0);
            } while (t > 0);
            ASSERT_EQ(e.end(), 0);
            const auto& b = e.context().mass_balance;
            const double in = b.routing_init_storage + b.routing_dry_weather + b.routing_external;
            // The backwatered pipe opens half full (its port end is dry) and is full after the
            // first step, when the backwater has filled it; the node cannot pay that 0.039 ft3
            // fill from its empty port and the Richards branch drops the debit (issue #295).
            // The stock seed hid it by opening the pipe full from the node's stack depth.
            const double water_tol = (backwater && conduit) ? .05 : .01;
            EXPECT_NEAR(in,
                        b.routing_final_storage + b.routing_outflow + b.routing_flooding +
                            b.routing_evap_loss + b.routing_seep_loss,
                        water_tol);
            const double massin =
                b.qual_routing_init[0] + b.qual_routing_ex_in[0] + b.qual_routing_dw_in[0];
            EXPECT_NEAR(massin,
                        b.qual_routing_final[0] + b.qual_routing_outflow[0] +
                            b.qual_routing_flood[0] + b.qual_routing_reacted[0] +
                            b.qual_routing_seep[0],
                        std::max(.001, massin * .001));
            EXPECT_GT(e.context().node_subtypes.storages.lid_state[0].richards_report.accepted, 0);
            e.close();
        }
}

TEST(LidNodes, DryClassicalMobileRoundoffCannotBecomeNegativeHydraulicInventory) {
    auto c = model();
    lidnode::initialize(c);
    auto& s = c.node_subtypes.storages.lid_state[0];
    for (auto& cell : s.cells)
        cell.conductivity = 0;
    c.nodes.volume[0] = 0;
    c.nodes.depth[0] = 0;
    c.nodes.lat_flow[0] = 0;
    const double held =
        std::accumulate(s.cells.begin(), s.cells.end(), 0., [](double v, const auto& cell) {
            return v + cell.theta * cell.geometric_volume;
        });
    ASSERT_GT(held, 0);
    s.held_volume = std::nextafter(held, 0.);
    const auto before = s.held_volume;
    lidnode::prepareStep(c, .7, 0);
    EXPECT_GE(c.nodes.volume[0], 0);
    EXPECT_DOUBLE_EQ(c.nodes.volume[0], 0);
    EXPECT_NEAR(c.nodes.volume[0] + s.held_volume, before,
                16 * std::numeric_limits<double>::epsilon() * std::max(1., held));
    EXPECT_DOUBLE_EQ(s.evap_volume, 0);
    EXPECT_DOUBLE_EQ(c.nodes.lat_flow[0], 0);
}
TEST(LidNodes, ClassicalMobileCorrectionDoesNotHideMaterialWaterDeficits) {
    auto c = model();
    lidnode::initialize(c);
    auto& s = c.node_subtypes.storages.lid_state[0];
    for (auto& cell : s.cells)
        cell.conductivity = 0;
    c.nodes.volume[0] = 0;
    c.nodes.depth[0] = 0;
    c.nodes.lat_flow[0] = 0;
    const double held =
        std::accumulate(s.cells.begin(), s.cells.end(), 0., [](double v, const auto& cell) {
            return v + cell.theta * cell.geometric_volume;
        });
    s.held_volume = held - 1e-4;
    lidnode::prepareStep(c, .7, 0);
    EXPECT_LT(c.nodes.volume[0], -1e-5);
}

TEST(LidNodes, BottomGrammarAndInputRoundTripPreserveDefaultAndExplicitOwners) {
    for (auto mode : {LidNodeBottom::Current, LidNodeBottom::Sealed, LidNodeBottom::MeshAquifer}) {
        auto c = model();
        c.node_subtypes.storages.lid[0].bottom = mode;
        const auto path =
            (richardsArtifacts() / ("bottom_" + std::to_string(int(mode)) + ".inp")).string();
        ASSERT_EQ(inp_writer::writeInpFile(c, path), 0);
        std::ifstream in(path);
        std::string text((std::istreambuf_iterator<char>(in)), {});
        if (mode == LidNodeBottom::Current)
            EXPECT_NE(text.find("S Stack 10\n"), std::string::npos);
        else
            EXPECT_NE(
                text.find(mode == LidNodeBottom::Sealed ? "BOTTOM SEALED" : "BOTTOM MESH_AQUIFER"),
                std::string::npos);
        SimulationContext reread;
        DefaultInputPlugin plugin;
        ASSERT_EQ(plugin.read(path, reread), 0);
        input::resolve_cross_references(reread);
        ASSERT_TRUE(reread.errors.empty());
        EXPECT_EQ(reread.node_subtypes.storages.lid[0].bottom, mode);
    }
    for (const auto& row : {"S Stack 10 BOTTOM BAD", "S Stack 10 SEALED",
                            "S Stack 10 BOTTOM SEALED EXTRA", "S Stack 10 BOTTOM", "S"}) {
        auto c = model();
        c.node_subtypes.storages.lid[0] = {};
        lidnode::readNodes(c, {row});
        EXPECT_FALSE(c.errors.empty());
        EXPECT_EQ(c.node_subtypes.storages.lid[0].control, -1);
    }
    auto c = model();
    c.node_subtypes.storages.lid[0] = {};
    lidnode::readNodes(c, {"S Stack 10 bottom current"});
    EXPECT_TRUE(c.errors.empty());
    EXPECT_EQ(c.node_subtypes.storages.lid[0].bottom, LidNodeBottom::Current);
}
TEST(LidNodes, BottomApiPreservesOwnerAcrossAssignmentEditsAndRejectsInvalidEdits) {
    SWMMEngine e;
    e.context() = model();
    e.context().state = EngineState::OPENED;
    auto h = reinterpret_cast<SWMM_Engine>(&e);
    int mode = -1;
    ASSERT_EQ(swmm_node_get_lid_bottom(h, 0, &mode), SWMM_OK);
    EXPECT_EQ(mode, 0);
    ASSERT_EQ(swmm_node_set_lid_bottom(h, 0, 1), SWMM_OK);
    ASSERT_EQ(swmm_node_set_lid(h, 0, 0, 35), SWMM_OK);
    ASSERT_EQ(swmm_node_get_lid_bottom(h, 0, &mode), SWMM_OK);
    EXPECT_EQ(mode, 1);
    EXPECT_EQ(swmm_node_set_lid_bottom(h, 1, 1), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_node_set_lid_bottom(h, 0, 3), SWMM_ERR_BADPARAM);
    e.context().state = EngineState::RUNNING;
    EXPECT_EQ(swmm_node_set_lid_bottom(h, 0, 0), SWMM_ERR_LIFECYCLE);
    e.context().state = EngineState::OPENED;
    ASSERT_EQ(swmm_node_set_lid(h, 0, -1, 0), SWMM_OK);
    ASSERT_EQ(swmm_node_get_lid_bottom(h, 0, &mode), SWMM_OK);
    EXPECT_EQ(mode, 0);
}
TEST(LidNodes, SealedClassicalBottomSuppressesLegacySeepageWithoutChangingSharedControl) {
    auto c = model();
    c.nodes.init_depth[0] = c.nodes.depth[0] = 2;
    c.node_subtypes.storages.exfil_ksat[0] = .001;
    lidnode::initialize(c);
    exfil::ExfilSolver solver;
    solver.init(c);
    solver.computeAll(c, 5);
    ASSERT_GT(c.node_subtypes.storages.exfil_rate[0], 0);
    const auto params = c.lid_controls.node_layers[0].back().params;
    c.node_subtypes.storages.lid[0].bottom = LidNodeBottom::Sealed;
    solver.computeAll(c, 5);
    EXPECT_DOUBLE_EQ(c.node_subtypes.storages.exfil_rate[0], 0);
    EXPECT_DOUBLE_EQ(lidnode::bottomConductivity(c, 0), 0);
    EXPECT_EQ(c.lid_controls.node_layers[0].back().params, params);
    c.node_subtypes.storages.lid[0].bottom = LidNodeBottom::Current;
    EXPECT_DOUBLE_EQ(lidnode::bottomConductivity(c, 0), .5);
}
TEST(LidNodes, SealedRichardsRetainsBottomWaterAndStillEvaporates) {
    for (auto mode : {LidNodeBottom::Current, LidNodeBottom::Sealed}) {
        auto c = richardsModel();
        c.lid_controls.node_layers[0].back().params[0] = .5;
        c.node_subtypes.storages.lid[0].bottom = mode;
        c.nodes.init_depth[0] = c.nodes.depth[0] = 2;
        c.node_subtypes.storages.evap_frac[0] = 1;
        lidnode::initialize(c);
        const double initial = c.nodes.volume[0] + lidnode::heldVolume(c, 0);
        c.nodes.lat_flow[0] = 0;
        lidnode::prepareStep(c, 10, 1.e-5);
        lidnode::resetPorts(c);
        lidnode::finishStep(c);
        const auto& st = c.node_subtypes.storages;
        EXPECT_GT(st.evap_loss[0], 0);
        if (mode == LidNodeBottom::Sealed)
            EXPECT_DOUBLE_EQ(st.exfil_loss[0], 0);
        else
            EXPECT_GT(st.exfil_loss[0], 0);
        EXPECT_NEAR(c.nodes.volume[0] + lidnode::heldVolume(c, 0) + st.evap_loss[0] +
                        st.exfil_loss[0],
                    initial, 1.e-10);
    }
}
TEST(LidNodes, MeshBottomInitializesButRequiresItsRoutingOwner) {
    for (bool richards : {false, true}) {
        auto c = richards ? richardsModel() : model();
        c.node_subtypes.storages.lid[0].bottom = LidNodeBottom::MeshAquifer;
        lidnode::validate(c);
        ASSERT_TRUE(c.errors.empty()); // authoring is allowed
        lidnode::initialize(c);
#ifdef OPENSWMM_HAS_2D
        ASSERT_TRUE(c.errors.empty());
        if (richards)
            EXPECT_THROW(lidnode::prepareStep(c, 1, 0), std::runtime_error);
#else
        ASSERT_FALSE(c.errors.empty());
        EXPECT_NE(c.errors.front().find("2D groundwater"), std::string::npos);
#endif
    }
}
#ifdef LID_TEST_GEOPACKAGE
TEST(LidNodes, GeoPackageBottomOwnerRoundTripOldReadAndSaveMigration) {
    auto c = richardsModel();
    c.lid_controls.surface.resize(1);
    c.lid_controls.soil.resize(1);
    c.lid_controls.storage.resize(1);
    c.lid_controls.pavement.resize(1);
    c.lid_controls.drain.resize(1);
    c.lid_controls.drainmat.resize(1);
    c.lid_controls.removals.resize(1);
    const auto path = (richardsArtifacts() / "bottom_migration.gpkg").string();
    std::filesystem::remove(path);
    c.node_subtypes.storages.lid[0].bottom = LidNodeBottom::Sealed;
    ASSERT_EQ(gpkg::write_to_file(path, c, "old"), 0);
    SimulationContext restored;
    ASSERT_EQ(gpkg::read_from_file(path, restored, "old"), 0);
    EXPECT_EQ(restored.node_subtypes.storages.lid[0].bottom, LidNodeBottom::Sealed);
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "ALTER TABLE lid_nodes DROP COLUMN bottom_mode", nullptr, nullptr,
                           nullptr),
              SQLITE_OK);
    sqlite3_close(db);
    ASSERT_EQ(gpkg::read_from_file(path, restored, "old"), 0);
    EXPECT_EQ(restored.node_subtypes.storages.lid[0].bottom, LidNodeBottom::Current);
    c.node_subtypes.storages.lid[0].bottom = LidNodeBottom::MeshAquifer;
    ASSERT_EQ(gpkg::write_to_file(path, c, "new"), 0);
    ASSERT_EQ(gpkg::read_from_file(path, restored, "new"), 0);
    EXPECT_EQ(restored.node_subtypes.storages.lid[0].bottom, LidNodeBottom::MeshAquifer);
    ASSERT_EQ(gpkg::read_from_file(path, restored, "old"), 0);
    EXPECT_EQ(restored.node_subtypes.storages.lid[0].bottom, LidNodeBottom::Current);
}
#endif
#ifdef OPENSWMM_HAS_2D
TEST(LidNodes, AtomicBedAndBottomPreviewPublishAndStaleRejection) {
    SWMMEngine e;
    e.context() = model();
    e.context().state = EngineState::OPENED;
    auto h = reinterpret_cast<SWMM_Engine>(&e);
    ASSERT_EQ(swmm_gw2d_node_add(h, "S", -1, 0, 0, 0), SWMM_OK);
    ASSERT_EQ(swmm_gw2d_node_set_exchange(h, 0, 0), SWMM_OK);
    SWMM_GwNodeBed old{"S", -1, 1, 0, 0, 0, 0, 0}, next{"S", -1, 1, 1, 0, 0, 0, 40};
    SWMM_LidNodeBottomEdit owner{0, 0, 2};
    EXPECT_EQ(swmm_gw2d_node_replace(h, &old, 1, &next, 1, &owner, 1, 1),
              SWMM_ERR_BADPARAM); // inactive aquifer
    e.surfaceRouter2D().aquiferConfig().rows.push_back({});
    e.surfaceRouter2D().options().groundwater = 1;
    e.surfaceRouter2D().mesh().resize_triangles(1);
    ASSERT_EQ(swmm_gw2d_node_replace(h, &old, 1, &next, 1, &owner, 1, 0), SWMM_OK);
    EXPECT_EQ(e.context().node_subtypes.storages.lid[0].bottom, LidNodeBottom::Current);
    int exchange = 1;
    swmm_gw2d_node_get_flags(h, 0, nullptr, &exchange, nullptr);
    EXPECT_EQ(exchange, 0);
    ASSERT_EQ(swmm_gw2d_node_replace(h, &old, 1, &next, 1, &owner, 1, 1), SWMM_OK);
    EXPECT_EQ(e.context().node_subtypes.storages.lid[0].bottom, LidNodeBottom::MeshAquifer);
    EXPECT_EQ(swmm_gw2d_node_replace(h, &old, 1, &old, 1, nullptr, 0, 1), SWMM_ERR_BADPARAM);
    auto bad = next;
    bad.exchange = 0;
    EXPECT_EQ(swmm_gw2d_node_replace(h, &next, 1, &bad, 1, nullptr, 0, 1), SWMM_ERR_BADPARAM);
    bad = next;
    bad.area = 0;
    EXPECT_EQ(swmm_gw2d_node_replace(h, &next, 1, &bad, 1, nullptr, 0, 1), SWMM_ERR_BADPARAM);
    owner = {0, 2, 1};
    ASSERT_EQ(swmm_gw2d_node_replace(h, &next, 1, &old, 1, &owner, 1, 1), SWMM_OK);
    EXPECT_EQ(e.context().node_subtypes.storages.lid[0].bottom, LidNodeBottom::Sealed);
}
TEST(LidNodes, AtomicBedsRejectInvalidRowsAndPreserveOptOutAndProvenance) {
    SWMMEngine e;
    e.context() = model();
    e.context().state = EngineState::OPENED;
    auto h = reinterpret_cast<SWMM_Engine>(&e);
    ASSERT_EQ(swmm_gw2d_node_add(h, "S", -1, 0, 0, 0), SWMM_OK);
    ASSERT_EQ(swmm_gw2d_node_set_exchange(h, 0, 0), SWMM_OK);
    ASSERT_EQ(swmm_gw2d_node_add(h, "O", 2, 3, 1, 4), SWMM_OK);
    SWMM_GwNodeBed old[] = {{"S", -1, 1, 0, 0, 0, 0, 0}, {"O", 2, 0, 1, 0, 3, 1, 4}};
    for (int failure = 0; failure < 6; ++failure) {
        auto bad = old[1];
        if (failure == 0)
            bad.node = "Missing";
        if (failure == 1)
            bad.node = "s";
        if (failure == 2)
            bad.kc = std::numeric_limits<double>::quiet_NaN();
        if (failure == 3)
            bad.dc = 0;
        if (failure == 4)
            bad.automatic = 1;
        if (failure == 5)
            bad.exchange = 2;
        SWMM_GwNodeBed next[] = {old[0], bad};
        EXPECT_EQ(swmm_gw2d_node_replace(h, old, 2, next, 2, nullptr, 0, 1), SWMM_ERR_BADPARAM);
        EXPECT_EQ(swmm_gw2d_node_replace(h, old, 2, old, 2, nullptr, 0, 0), SWMM_OK);
    }
    SWMM_GwNodeBed next[] = {old[0], old[1]};
    next[1].area = 7;
    ASSERT_EQ(swmm_gw2d_node_replace(h, old, 2, next, 2, nullptr, 0, 1), SWMM_OK);
    int locate = 0, exchange = 1, automatic = 1;
    swmm_gw2d_node_get_flags(h, 0, &locate, &exchange, &automatic);
    EXPECT_EQ(locate, 1);
    EXPECT_EQ(exchange, 0);
    EXPECT_EQ(automatic, 0);
    ASSERT_EQ(swmm_gw2d_node_replace(h, next, 2, old, 2, nullptr, 0, 1), SWMM_OK);
    e.surfaceRouter2D().aquiferConfig().node_beds[1].automatic = true;
    old[1].automatic = 1;
    ASSERT_EQ(swmm_gw2d_node_replace(h, old, 2, old, 2, nullptr, 0, 1), SWMM_OK);
    next[1].automatic = 1;
    EXPECT_EQ(swmm_gw2d_node_replace(h, old, 2, next, 2, nullptr, 0, 1), SWMM_ERR_BADPARAM);
}
TEST(LidNodes, SealedMasksOutsideAutoBedResolutionWithoutChangingAuthoredFlags) {
    auto c = model();
    c.node_subtypes.storages.lid[0].bottom = LidNodeBottom::Sealed;
    twoD::MeshData mesh;
    mesh.resize_triangles(1);
    twoD::SubsurfaceConfig cfg;
    cfg.options.node_auto = false;
    cfg.rows.push_back({});
    twoD::GwNodeBed bed;
    bed.locate = true;
    cfg.node_beds.push_back(bed);
    std::vector<std::string> names{"S"};
    EXPECT_TRUE(twoD::resolveSubsurface(c, mesh, cfg, names, 1).empty());
    EXPECT_TRUE(cfg.node_beds[0].exchange);
    EXPECT_TRUE(cfg.node_beds[0].locate);
    c.node_subtypes.storages.lid[0].bottom = LidNodeBottom::Current;
    EXPECT_FALSE(twoD::resolveSubsurface(c, mesh, cfg, names, 1).empty());
}
#endif

#ifdef OPENSWMM_HAS_2D
TEST(LidNodes, SealedRuntimeMasksAuthoredAndAutomaticBedsForBothFlowModels) {
    for (bool richards : {false, true})
        for (bool authored : {false, true}) {
            auto stem = (richardsArtifacts() /
                         ("sealed_mesh_" + std::to_string(richards) + std::to_string(authored)))
                            .string();
            std::ofstream f(stem + ".inp");
            f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2004\nEND_DATE 01/01/2004\nEND_TIME 00:01:00\nROUTING_STEP 1\nVARIABLE_STEP 0\nREPORT_STEP 00:00:10\nIGNORE_QUALITY YES\n"
              << "[STORAGE]\nS 0 2 1 FUNCTIONAL 0 0 100 0 0\n[LID_CONTROLS]\nStack NODE\nStack SURFACE 6 .1\nStack MEDIA 12 .45 .2 .08 2 10 3\nStack AGGREGATE 6 .4 100\nStack BOTTOM .5 0\n[LID_NODES]\nS Stack 10 BOTTOM SEALED\n";
            if (richards)
                f << "[LID_RICHARDS]\nStack OPTIONS 4 1e-7 1e-5 30\nStack 2 .03 2 1.6 .5 .0001\nStack 3 .03 2 1.6 .5 .0001\n";
            f << "[COORDINATES]\nS 2 2\n[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 1\nREPORT_2D NO\n[2D_VERTICES]\n0 0 0\n10 0 0\n10 10 0\n0 10 0\n[2D_TRIANGLES]\n0 1 2 .03 0\n0 2 3 .03 0\n[2D_AQUIFER]\n* 36 4 .45 .1 2\n[2D_AQUIFER_OPTIONS]\nGW_ET NONE\n";
            if (authored)
                f << "NODE_ENROLMENT ROWS\n[2D_AQUIFER_NODE]\nS AUTO AREA 40\n";
            f.close();
            SWMMEngine e;
            ASSERT_EQ(e.open((stem + ".inp").c_str(), (stem + ".rpt").c_str(), nullptr), 0);
            ASSERT_EQ(e.initialize(), 0);
            ASSERT_TRUE(e.surfaceRouter2D().subsurface().active());
            const auto& saved = e.surfaceRouter2D().aquiferConfig().node_beds;
            ASSERT_EQ(saved.size(), 1u);
            EXPECT_TRUE(saved[0].exchange);
            EXPECT_EQ(saved[0].automatic, !authored);
            ASSERT_EQ(e.surfaceRouter2D().subsurface().nodeBeds().size(), 1u);
            EXPECT_EQ(e.surfaceRouter2D().subsurface().nodeBeds()[0].cell, -1);
            EXPECT_FALSE(e.context().nodes.aquifer2d_bed[0]);
            ASSERT_EQ(e.start(0), 0);
            double t = 0;
            ASSERT_EQ(e.step(&t), 0);
            EXPECT_DOUBLE_EQ(e.context().node_subtypes.storages.exfil_loss[0], 0);
            auto h = reinterpret_cast<SWMM_Engine>(&e);
            double exchanged = 1;
            ASSERT_EQ(swmm_gw2d_get_ledger(h, SWMM_GW2D_LED_NODE, &exchanged), SWMM_OK);
            EXPECT_DOUBLE_EQ(exchanged, 0);
            ASSERT_EQ(e.end(), 0);
            ASSERT_EQ(e.close(), 0);
        }
}
#endif

TEST(LidNodes, BaseContactAreaUsesAuthoredGeometryWithoutPoreOrWholeCellSubstitution) {
    SWMMEngine e;
    e.context() = model();
    auto& c = e.context();
    c.state = EngineState::OPENED;
    double area = -1;
    ASSERT_EQ(swmm_lid_node_base_area(&e, 0, &area), SWMM_OK);
    EXPECT_DOUBLE_EQ(area, 100.);
    c.node_subtypes.storages.a[0] = 1;
    c.node_subtypes.storages.b[0] = 2;
    c.node_subtypes.storages.c[0] = 0;
    ASSERT_EQ(swmm_lid_node_base_area(&e, 0, &area), SWMM_OK);
    EXPECT_EQ(area, 0.);
    area = 123;
    EXPECT_NE(swmm_lid_node_base_area(&e, 1, &area), SWMM_OK);
    EXPECT_EQ(area, 123);
    c.state = EngineState::RUNNING;
    EXPECT_EQ(swmm_lid_node_base_area(&e, 0, &area), SWMM_ERR_LIFECYCLE);
}

// Physics review E9/E12 (2026-10-15): reaction species have no LID layer
// adapter. A classical LID node ran them as a plain tank that bypassed the
// retained cells, ports and layer treatment, and LID capture shrank the
// shared mixing volume without removing species mass (probe P10: X ended
// at 10.24 against a 10 mg/L source under a 2/day decay). Until the adapter
// exists the combination is refused, as it already is for Richards nodes.
// Water age and heat keep working on classical LID nodes.
TEST(LidNodes, ReactionSpeciesAreRefusedOnClassicalLidNodes) {
    auto c = model();
    lidnode::sync(c, 0);
    lidnode::validate(c);
    ASSERT_TRUE(c.errors.empty()) << c.errors.front();
    c.reactions.configured = true;
    lidnode::validate(c);
    ASSERT_FALSE(c.errors.empty()) << "reaction species accepted on a classical LID node";
    EXPECT_NE(c.errors.back().find("LID node S"), std::string::npos) << c.errors.back();
    EXPECT_NE(c.errors.back().find("reaction species"), std::string::npos) << c.errors.back();
    for (int option = 0; option < 2; ++option) {
        auto ok = model();
        lidnode::sync(ok, 0);
        if (option == 0)
            ok.options.water_age = true;
        else
            ok.options.heat_transport = true;
        lidnode::validate(ok);
        EXPECT_TRUE(ok.errors.empty()) << (ok.errors.empty() ? "" : ok.errors.front());
    }
}

TEST(LidNodes, EditorSnapshotRestoresClearedAnchorsAndLeavesSharedControlNodesExact) {
    SWMMEngine engine;
    engine.context() = model();
    auto& c = engine.context();
    c.state = EngineState::OPENED;
    auto e = reinterpret_cast<SWMM_Engine>(&engine);
    c.nodes.resize(3);
    c.node_names.add("Control");
    c.node_subtypes.set_node_type(c.nodes, 2, NodeType::STORAGE);
    c.node_subtypes.storages.lid[c.node_subtypes.storage_row(2)] = {0, 65};
    ASSERT_EQ(swmm_link_add(e, "Drain", SWMM_LINK_ORIFICE), SWMM_OK);
    ASSERT_EQ(swmm_link_set_nodes(e, 0, 0, 1), SWMM_OK);
    ASSERT_EQ(swmm_lid_node_outlet_set(e, 0, 3, 0), SWMM_OK);
    c.nodes.full_depth[2] = 19.123456789012345;
    c.links.offset1[0] = .123456789012345;
    SWMM_StorageLidState before{}, clear{}, got{};
    SWMM_StorageLidAnchor anchor{}, buffer[1]{};
    int count = -1;
    ASSERT_EQ(swmm_storage_lid_get(e, 0, &before), SWMM_OK);
    ASSERT_EQ(swmm_storage_lid_anchor_get(e, 0, &anchor), SWMM_OK);
    ASSERT_EQ(swmm_storage_lid_prepare(e, 0, -1, 10, 0, &clear, buffer, 1, &count), SWMM_OK);
    EXPECT_EQ(count, 0);
    EXPECT_EQ(c.lid_node_outlets.size(), 1u);
    EXPECT_EQ(clear.max_depth_ft, before.max_depth_ft);
    ASSERT_EQ(swmm_storage_lid_replace(e, 0, &clear, nullptr, 0), SWMM_OK);
    EXPECT_TRUE(c.lid_node_outlets.empty());
    ASSERT_EQ(swmm_storage_lid_replace(e, 0, &before, &anchor, 1), SWMM_OK);
    ASSERT_EQ(swmm_storage_lid_get(e, 0, &got), SWMM_OK);
    EXPECT_EQ(got.control, before.control);
    EXPECT_DOUBLE_EQ(got.saturation, before.saturation);
    EXPECT_DOUBLE_EQ(c.links.offset1[0], anchor.offset_up_ft);
    EXPECT_DOUBLE_EQ(c.nodes.full_depth[2], 19.123456789012345);
    auto invalid = anchor;
    invalid.crest_ft = NAN;
    EXPECT_EQ(swmm_storage_lid_replace(e, 0, &clear, &invalid, 1), SWMM_ERR_BADPARAM);
    EXPECT_EQ(c.lid_node_outlets.size(), 1u);
    ASSERT_EQ(swmm_node_set_lid(e, 0, 0, 75), SWMM_OK);
    EXPECT_DOUBLE_EQ(c.links.offset1[0], anchor.offset_up_ft);
    EXPECT_DOUBLE_EQ(c.nodes.full_depth[2], 19.123456789012345);
    // Clearing an unassigned node at the other end must not delete the LID owner's anchor.
    c.nodes.resize(4);
    c.node_names.add("Plain");
    c.node_subtypes.set_node_type(c.nodes, 3, NodeType::STORAGE);
    c.nodes.full_depth[3] = 1.0;
    c.links.node2[0] = 3;
    SWMM_StorageLidState plain{};
    ASSERT_EQ(swmm_storage_lid_get(e, 3, &plain), SWMM_OK);
    ASSERT_EQ(plain.control, -1);
    ASSERT_EQ(plain.bottom, 0);
    ASSERT_TRUE(std::isfinite(plain.max_depth_ft));
    ASSERT_EQ(swmm_node_set_lid(e, 3, -1, 0), SWMM_OK);
    EXPECT_EQ(c.lid_node_outlets.size(), 1u);
}

TEST(LidNodes, CompleteProfileValidationIsPureIncludingAssignedGeometry) {
    SWMMEngine engine;
    engine.context() = richardsModel();
    auto& c = engine.context();
    c.state = EngineState::OPENED;
    const auto h = reinterpret_cast<SWMM_Engine>(&engine);
    SWMM_LidNodeLayer rows[4]{};
    SWMM_LidRichardsMaterial materials[4]{};
    SWMM_LidRichardsOptions options{};
    ASSERT_EQ(swmm_lid_richards_options_get(h, 0, &options), SWMM_OK);
    for (int i = 0; i < 4; ++i) {
        ASSERT_EQ(swmm_lid_node_layer_get(h, 0, i, &rows[i]), SWMM_OK);
        ASSERT_EQ(swmm_lid_richards_material_get(h, 0, i, &materials[i]), SWMM_OK);
    }
    const auto before = c.lid_controls.node_layers[0];
    const auto depths = c.nodes.full_depth;
    rows[1].params[0] *= 2;
    ASSERT_EQ(swmm_lid_node_validate_flow(h, 0, rows, 4, nullptr, 0, &options, materials), SWMM_OK);
    EXPECT_EQ(c.nodes.full_depth, depths);
    EXPECT_EQ(c.lid_controls.node_layers[0][1].params, before[1].params);
    EXPECT_DOUBLE_EQ(c.lid_controls.node_layers[0][1].retention.alpha, before[1].retention.alpha);
    materials[1].alpha = 0;
    EXPECT_EQ(swmm_lid_node_validate_flow(h, 0, rows, 4, nullptr, 0, &options, materials),
              SWMM_ERR_BADPARAM);
    EXPECT_EQ(c.nodes.full_depth, depths);
    EXPECT_EQ(c.lid_controls.node_layers[0][1].params, before[1].params);
    c.state = EngineState::RUNNING;
    EXPECT_EQ(swmm_lid_node_validate_flow(h, 0, rows, 4, nullptr, 0, &options, materials),
              SWMM_ERR_LIFECYCLE);
}

TEST(LidNodes, StandardExtraFieldsPreserveSiblingsAndTypePreflightDoesNotMutate) {
    SWMMEngine engine;
    auto& c = engine.context();
    c.state = EngineState::BUILDING;
    const auto h = reinterpret_cast<SWMM_Engine>(&engine);
    ASSERT_EQ(swmm_lid_add(h, "Design", 0), SWMM_OK);
    ASSERT_EQ(swmm_lid_set_surface(h, 0, 6, .1, 2), SWMM_OK);
    ASSERT_EQ(swmm_lid_set_soil(h, 0, 12, .45, .2, .08, 2, 10), SWMM_OK);
    const auto surface = c.lid_controls.surface[0];
    const auto soil = c.lid_controls.soil[0];
    for (int field = 0; field < 7; ++field) {
        const double value = field == SWMM_LID_SURFACE_VEGETATION ? .25 : 3.25 + field;
        ASSERT_EQ(swmm_lid_set_extra(h, 0, field, value), SWMM_OK);
        double got = -1;
        ASSERT_EQ(swmm_lid_get_extra(h, 0, field, &got), SWMM_OK);
        EXPECT_DOUBLE_EQ(got, value);
        EXPECT_EQ(swmm_lid_set_extra(h, 0, field, NAN), SWMM_ERR_BADPARAM);
        ASSERT_EQ(swmm_lid_get_extra(h, 0, field, &got), SWMM_OK);
        EXPECT_DOUBLE_EQ(got, value);
    }
    EXPECT_DOUBLE_EQ(c.lid_controls.surface[0][0], surface[0]);
    EXPECT_DOUBLE_EQ(c.lid_controls.surface[0][2], surface[2]);
    for (int i = 0; i < 6; ++i)
        EXPECT_DOUBLE_EQ(c.lid_controls.soil[0][i], soil[i]);
    EXPECT_EQ(swmm_lid_set_extra(h, 0, SWMM_LID_SURFACE_VEGETATION, 1), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_lid_get_extra(h, 0, 99, nullptr), SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_lid_validate_type(h, 0, 4), SWMM_OK);
    EXPECT_EQ(c.lid_controls.lid_type[0], "BC");
    ASSERT_EQ(swmm_lid_set_type(h, 0, 4), SWMM_OK);
    EXPECT_EQ(c.lid_controls.lid_type[0], "PP");
    EXPECT_DOUBLE_EQ(c.lid_controls.surface[0][1], .25);
    ASSERT_EQ(swmm_lid_add(h, "Node", 8), SWMM_OK);
    EXPECT_EQ(swmm_lid_set_extra(h, 1, 0, .1), SWMM_ERR_BADPARAM);
    c.state = EngineState::RUNNING;
    EXPECT_EQ(swmm_lid_set_extra(h, 0, 0, .1), SWMM_ERR_LIFECYCLE);
}
