@page hydraulics_ref_ch9_two_dimensional Chapter 9: Two-Dimensional Overland Flow Analysis

@tableofcontents

\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_

Chapters 3, 4 and 8 all solve one-dimensional flow along a conduit. When
a sewer surcharges, the water that leaves the network spreads over the
street, ponds behind a kerb, follows the terrain rather than the pipe,
and re-enters the network somewhere else. @ref hydraulics_ref_ch2_hydraulic_model "Chapter 2"'s node-link model
has no representation for any of that: SWMM 5 either discards the
overflow or holds it in a fictitious ponded area above the node, to be
returned to the same node later.

This chapter documents the optional two-dimensional overland-flow
domain OpenSWMM provides for that water — a cell-centred finite-volume
solver for the local-inertial shallow-water equations on an unstructured
triangular mesh, coupled bidirectionally to the node-link network.

The module is activated by the presence of a mesh in the project
(`[2D_VERTICES]` and `[2D_TRIANGLES]`, inline or via `[2D_MESH_FILE]`)
rather than by a routing option. `IGNORE_2D YES` disables it while leaving the
mesh parsed and editable. The 1D network continues to route by whatever
`FLOW_ROUTING` selects; the 2D domain supplements the network routing
rather than replacing it.

## 9.1 What the method adds

**A surface that is a domain in its own right.** Ponded
volume in the node-link model belongs to the node it came from. On the
2D mesh it belongs to the terrain: it flows downhill, splits at a crown,
pools in a sag, and drains into whichever inlet it reaches. Which node
receives the water is an outcome of the calculation rather than an
input to it.

Figure 9-1 places the two domains side by side: the node–link network of
Chapters 3, 4 and 8 with its routing and pressurisation alternatives, the
overland surface of this chapter with its three momentum closures, and the
exchange pathways that join them — vertex and cell coupling, street inlet
capture, and the node–bed exchange of a mesh aquifer.

![Figure 9-1 The one-dimensional network and the two-dimensional surface: exchange pathways](figures/png/hydraulics_conceptual_1d2d.png)

*Figure 9-1 The one-dimensional network and the two-dimensional surface: exchange pathways*

<div class="fig-hotspots" data-fig="hydraulics_conceptual_1d2d">
<span class="hs" data-box="0.0300,0.0798,0.4505,0.1011">@ref hydrology_ref_ch2_meteorology "Precipitation"</span>
<span class="hs" data-box="0.0360,0.1011,0.0963,0.1181">@ref engine_manual_sect_RAINGAGES "rain gages"</span>
<span class="hs" data-box="0.1008,0.1011,0.2279,0.1181">@ref hydrology_ref_ch6_snowmelt "rain · snow split (SCF)"</span>
<span class="hs" data-box="0.2324,0.1011,0.3081,0.1181">@ref hydrology_ref_ch2_meteorology "scale factors"</span>
<span class="hs" data-box="0.4595,0.0798,0.8800,0.1011">@ref hydrology_ref_ch2_meteorology "Climate"</span>
<span class="hs" data-box="0.4655,0.1011,0.5310,0.1181">@ref engine_manual_sect_TEMPERATURE "temperature"</span>
<span class="hs" data-box="0.5355,0.1011,0.8525,0.1181">@ref engine_manual_sect_EVAPORATION "evaporation: constant · monthly · series · Hargreaves · file"</span>
<span class="hs" data-box="0.4655,0.1229,0.4950,0.1400">@ref engine_manual_sect_TEMPERATURE "wind"</span>
<span class="hs" data-box="0.4995,0.1229,0.6112,0.1400">@ref hydrology_ref_ch2_meteorology "humidity · dew point"</span>
<span class="hs" data-box="0.6157,0.1229,0.7274,0.1400">@ref hydrology_ref_ch2_meteorology "prescribed PET (API)"</span>
<span class="hs" data-box="0.0300,0.2160,0.2455,0.2372">@ref hydrology_ref_ch6_snowmelt "Snowmelt"</span>
<span class="hs" data-box="0.0360,0.2372,0.2606,0.2543">@ref hydrology_ref_ch6_snowmelt "degree-day · heat budget · areal depletion"</span>
<span class="hs" data-box="0.2545,0.2160,0.4700,0.2372">@ref hydrology_ref_ch3_surface_runoff "Runoff"</span>
<span class="hs" data-box="0.2605,0.2372,0.3670,0.2543">@ref hydrology_ref_ch3_surface_runoff "nonlinear reservoir"</span>
<span class="hs" data-box="0.2605,0.2591,0.3619,0.2762">@ref engine_manual_sect_SUBAREAS "depression storage"</span>
<span class="hs" data-box="0.2605,0.2809,0.4286,0.2980">@ref engine_manual_sect_SUBAREAS "routing to another subcatchment"</span>
<span class="hs" data-box="0.0300,0.2703,0.2455,0.2915">@ref hydrology_ref_ch4_infiltration "Infiltration"</span>
<span class="hs" data-box="0.0360,0.2915,0.0758,0.3086">@ref hydrology_ref_ch4_infiltration "Horton"</span>
<span class="hs" data-box="0.0803,0.2915,0.1663,0.3086">@ref hydrology_ref_ch4_infiltration "modified Horton"</span>
<span class="hs" data-box="0.1708,0.2915,0.2311,0.3086">@ref hydrology_ref_ch4_infiltration "Green-Ampt"</span>
<span class="hs" data-box="0.0360,0.3134,0.1425,0.3305">@ref hydrology_ref_ch4_infiltration "modified Green-Ampt"</span>
<span class="hs" data-box="0.1470,0.3134,0.2176,0.3305">@ref hydrology_ref_ch4_infiltration "curve number"</span>
<span class="hs" data-box="0.2545,0.3140,0.4700,0.3352">@ref quality_ref_ch6_lid_controls "LID controls"</span>
<span class="hs" data-box="0.2605,0.3352,0.3876,0.3523">@ref quality_ref_ch6_lid_controls "layered units (8 types)"</span>
<span class="hs" data-box="0.2605,0.3571,0.3722,0.3742">@ref quality_ref_ch6_lid_controls "LID as storage nodes"</span>
<span class="hs" data-box="0.3767,0.3571,0.4627,0.3742">@ref quality_ref_ch6_lid_controls "detailed output"</span>
<span class="hs" data-box="0.0300,0.3464,0.2455,0.3677">@ref quality_ref_ch3_pollutant_buildup "Surface quality"</span>
<span class="hs" data-box="0.0360,0.3677,0.1939,0.3848">@ref quality_ref_ch3_pollutant_buildup "buildup · washoff by land use"</span>
<span class="hs" data-box="0.0360,0.3895,0.1220,0.4066">@ref engine_manual_sect_LANDUSES "street sweeping"</span>
<span class="hs" data-box="0.1265,0.3895,0.1920,0.4066">@ref quality_ref_ch10_mesh_quality "MSX species"</span>
<span class="hs" data-box="0.5300,0.2160,0.7005,0.2372">@ref hydrology_ref_ch8_mesh_surface "Rain on the mesh"</span>
<span class="hs" data-box="0.5360,0.2372,0.6323,0.2543">@ref hydrology_ref_ch8_mesh_surface "natural neighbour"</span>
<span class="hs" data-box="0.6368,0.2372,0.6766,0.2543">@ref engine_manual_sect_2D_OPTIONS "system"</span>
<span class="hs" data-box="0.7095,0.2160,0.8800,0.2372">@ref hydrology_ref_ch8_mesh_surface "Per-cell infiltration"</span>
<span class="hs" data-box="0.7155,0.2372,0.9042,0.2543">@ref hydrology_ref_ch8_mesh_surface "Horton · Green-Ampt · CN · constant"</span>
<span class="hs" data-box="0.7155,0.2591,0.9504,0.2762">@ref engine_manual_sect_2D_INFILTRATION_OPTIONS "→ lost · subcatchment aquifer · mesh aquifer"</span>
<span class="hs" data-box="0.5300,0.2703,0.7005,0.2915">@ref hydraulics_ref_ch9_two_dimensional "Overland flow"</span>
<span class="hs" data-box="0.5360,0.2915,0.6169,0.3086">@ref hydraulics_ref_ch9_two_dimensional "local inertial"</span>
<span class="hs" data-box="0.5360,0.3134,0.6374,0.3305">@ref hydraulics_ref_ch9_two_dimensional "full shallow water"</span>
<span class="hs" data-box="0.5360,0.3352,0.6169,0.3523">@ref hydraulics_ref_ch9_two_dimensional "diffusive wave"</span>
<span class="hs" data-box="0.6214,0.3352,0.6920,0.3523">@ref hydraulics_ref_ch10_planned "IMEX / CVODE"</span>
<span class="hs" data-box="0.7095,0.2921,0.8800,0.3134">@ref hydraulics_ref_ch9_two_dimensional "Mesh and closure"</span>
<span class="hs" data-box="0.7155,0.3134,0.7707,0.3305">@ref hydraulics_ref_ch9_two_dimensional "triangles"</span>
<span class="hs" data-box="0.7752,0.3134,0.8099,0.3305">@ref hydraulics_ref_ch9_two_dimensional "quads"</span>
<span class="hs" data-box="0.7155,0.3352,0.7758,0.3523">@ref hydraulics_ref_ch9_two_dimensional "flat cells"</span>
<span class="hs" data-box="0.7803,0.3352,0.8458,0.3523">@ref hydraulics_ref_ch9_two_dimensional "VFR closure"</span>
<span class="hs" data-box="0.5300,0.3683,0.7005,0.3895">@ref quality_ref_ch10_mesh_quality "Surface quality · transport"</span>
<span class="hs" data-box="0.5360,0.3895,0.6939,0.4066">@ref quality_ref_ch10_mesh_quality "coverages · buildup · washoff"</span>
<span class="hs" data-box="0.5360,0.4114,0.6425,0.4285">@ref quality_ref_ch10_mesh_quality "species on the mesh"</span>
<span class="hs" data-box="0.7095,0.3683,0.8800,0.3895">@ref hydraulics_ref_ch9_two_dimensional "Backends"</span>
<span class="hs" data-box="0.7155,0.3895,0.7399,0.4066">@ref hydraulics_ref_ch9_two_dimensional "CPU"</span>
<span class="hs" data-box="0.7444,0.3895,0.7842,0.4066">@ref hydraulics_ref_ch9_two_dimensional "OpenMP"</span>
<span class="hs" data-box="0.7155,0.4114,0.8118,0.4285">@ref hydraulics_ref_ch9_two_dimensional "CUDA · HIP · SYCL"</span>
<span class="hs" data-box="0.8163,0.4114,0.8509,0.4285">@ref hydraulics_ref_ch10_planned "Metal"</span>
<span class="hs" data-box="0.0300,0.5032,0.2455,0.5245">@ref hydrology_ref_ch5_groundwater "Two-zone aquifer"</span>
<span class="hs" data-box="0.0360,0.5245,0.1887,0.5415">@ref hydrology_ref_ch5_groundwater "unsaturated + saturated zone"</span>
<span class="hs" data-box="0.0360,0.5463,0.2247,0.5634">@ref engine_manual_sect_AQUIFERS "percolation · deep percolation · ET"</span>
<span class="hs" data-box="0.0360,0.5682,0.1939,0.5852">@ref engine_manual_sect_GWF "lateral interflow, user [GWF]"</span>
<span class="hs" data-box="0.2545,0.5032,0.4700,0.5245">@ref hydrology_ref_ch9_mesh_groundwater "Groundwater transport"</span>
<span class="hs" data-box="0.2605,0.5245,0.4081,0.5415">@ref hydrology_ref_ch9_mesh_groundwater "advection–dispersion · heat"</span>
<span class="hs" data-box="0.5300,0.5032,0.8800,0.5245">@ref hydrology_ref_ch9_mesh_groundwater "Two-layer aquifer"</span>
<span class="hs" data-box="0.5360,0.5245,0.5809,0.5415">@ref hydrology_ref_ch9_mesh_groundwater "Gardner"</span>
<span class="hs" data-box="0.5854,0.5245,0.6201,0.5415">@ref hydrology_ref_ch9_mesh_groundwater "Russo"</span>
<span class="hs" data-box="0.6246,0.5245,0.6952,0.5415">@ref hydrology_ref_ch9_mesh_groundwater "Brooks–Corey"</span>
<span class="hs" data-box="0.6997,0.5245,0.7754,0.5415">@ref hydrology_ref_ch9_mesh_groundwater "van Genuchten"</span>
<span class="hs" data-box="0.5360,0.5463,0.7144,0.5634">@ref hydrology_ref_ch9_mesh_groundwater "closed form · enslaved · σ column"</span>
<span class="hs" data-box="0.7189,0.5463,0.8152,0.5634">@ref hydrology_ref_ch9_mesh_groundwater "Dunne return flow"</span>
<span class="hs" data-box="0.5360,0.5682,0.6323,0.5852">@ref hydrology_ref_ch9_mesh_groundwater "node–bed exchange"</span>
<span class="hs" data-box="0.6368,0.5682,0.7895,0.5852">@ref hydrology_ref_ch9_mesh_groundwater "capillary rise · boundary ET"</span>
<span class="hs" data-box="0.5360,0.5900,0.6528,0.6071">@ref hydrology_ref_ch9_mesh_groundwater "per-subcatchment mode"</span>
<span class="hs" data-box="0.0300,0.6787,0.3073,0.7000">@ref engine_manual_sect_JUNCTIONS "Nodes"</span>
<span class="hs" data-box="0.0360,0.7000,0.2401,0.7171">@ref engine_manual_sect_JUNCTIONS "junction · storage · divider · outfall"</span>
<span class="hs" data-box="0.0360,0.7219,0.1271,0.7389">@ref hydraulics_ref_ch3_dynamic_wave "virtual junction"</span>
<span class="hs" data-box="0.1316,0.7219,0.2125,0.7389">@ref hydraulics_ref_ch7_advanced_features "inlet junction"</span>
<span class="hs" data-box="0.3163,0.6787,0.5937,0.7000">@ref engine_manual_sect_CONDUITS "Links"</span>
<span class="hs" data-box="0.3223,0.7000,0.4391,0.7171">@ref hydraulics_ref_ch5_cross_section "conduits, 26 sections"</span>
<span class="hs" data-box="0.4436,0.7000,0.5245,0.7171">@ref hydraulics_ref_ch5_cross_section "street · dummy"</span>
<span class="hs" data-box="0.3223,0.7219,0.4289,0.7389">@ref hydraulics_ref_ch10_planned "Chebyshev irregular"</span>
<span class="hs" data-box="0.3223,0.7437,0.5623,0.7608">@ref engine_manual_sect_PUMPS "pumps · orifices · weirs · outlets · culverts"</span>
<span class="hs" data-box="0.3223,0.7656,0.4032,0.7826">@ref hydraulics_ref_ch5_cross_section "storage shapes"</span>
<span class="hs" data-box="0.4077,0.7656,0.4834,0.7826">@ref hydraulics_ref_ch7_advanced_features "HEC-22 inlets"</span>
<span class="hs" data-box="0.6027,0.6787,0.8800,0.7000">@ref hydraulics_ref_ch2_hydraulic_model "Flow routing"</span>
<span class="hs" data-box="0.6087,0.7000,0.6485,0.7171">@ref hydraulics_ref_ch2_hydraulic_model "steady"</span>
<span class="hs" data-box="0.6530,0.7000,0.7338,0.7171">@ref hydraulics_ref_ch4_kinematic_wave "kinematic wave"</span>
<span class="hs" data-box="0.7383,0.7000,0.8089,0.7171">@ref hydraulics_ref_ch3_dynamic_wave "dynamic wave"</span>
<span class="hs" data-box="0.6087,0.7219,0.6844,0.7389">@ref hydraulics_ref_ch8_finite_volume "finite volume"</span>
<span class="hs" data-box="0.6889,0.7219,0.7954,0.7389">@ref hydraulics_ref_ch8_lts "local time stepping"</span>
<span class="hs" data-box="0.6087,0.7437,0.6895,0.7608">@ref hydraulics_ref_ch10_planned "1D GPU backend"</span>
<span class="hs" data-box="0.0300,0.7549,0.3073,0.7762">@ref hydraulics_ref_ch3_dynamic_wave "Pressurisation"</span>
<span class="hs" data-box="0.0360,0.7762,0.0758,0.7932">@ref hydraulics_ref_ch3_dynamic_wave "EXTRAN"</span>
<span class="hs" data-box="0.0803,0.7762,0.1098,0.7932">@ref hydraulics_ref_ch3_dynamic_wave "slot"</span>
<span class="hs" data-box="0.1143,0.7762,0.1849,0.7932">@ref hydraulics_ref_ch3_dynamic_wave "dynamic slot"</span>
<span class="hs" data-box="0.1894,0.7762,0.2138,0.7932">@ref hydraulics_ref_ch3_dynamic_wave "TPA"</span>
<span class="hs" data-box="0.2183,0.7762,0.2684,0.7932">@ref hydraulics_ref_ch8_finite_volume "FV: slot"</span>
<span class="hs" data-box="0.0360,0.7980,0.0809,0.8151">@ref hydraulics_ref_ch8_finite_volume "FV: TPA"</span>
<span class="hs" data-box="0.0854,0.7980,0.1817,0.8151">@ref hydraulics_ref_ch8_finite_volume "FV: implicit head"</span>
<span class="hs" data-box="0.1862,0.7980,0.2825,0.8151">@ref hydraulics_ref_ch3_dynamic_wave "unsteady friction"</span>
<span class="hs" data-box="0.3163,0.7986,0.5937,0.8199">@ref hydraulics_ref_ch3_dynamic_wave "Node solution"</span>
<span class="hs" data-box="0.3223,0.8199,0.4289,0.8369">@ref hydraulics_ref_ch3_dynamic_wave "explicit continuity"</span>
<span class="hs" data-box="0.4334,0.8199,0.5656,0.8369">@ref hydraulics_ref_ch3_dynamic_wave "semi-implicit continuity"</span>
<span class="hs" data-box="0.3223,0.8417,0.4391,0.8588">@ref hydraulics_ref_ch3_anderson "Anderson acceleration"</span>
<span class="hs" data-box="0.4436,0.8417,0.5245,0.8588">@ref hydraulics_ref_ch10_planned "FV_NODE_* keys"</span>
<span class="hs" data-box="0.6027,0.7767,0.8800,0.7980">@ref quality_ref_ch5_transport_treatment "Transport"</span>
<span class="hs" data-box="0.6087,0.7980,0.6382,0.8151">@ref quality_ref_ch5_transport_treatment "CSTR"</span>
<span class="hs" data-box="0.6427,0.7980,0.7133,0.8151">@ref quality_ref_ch7_ard_transport "Eulerian ARD"</span>
<span class="hs" data-box="0.7178,0.7980,0.8038,0.8151">@ref quality_ref_ch7_ard_transport "Lagrangian LARD"</span>
<span class="hs" data-box="0.6087,0.8199,0.7306,0.8369">@ref quality_ref_ch7_ard_transport "random-walk dispersion"</span>
<span class="hs" data-box="0.7351,0.8199,0.8314,0.8369">@ref quality_ref_ch5_transport_treatment "first-order decay"</span>
<span class="hs" data-box="0.6087,0.8417,0.6844,0.8588">@ref quality_ref_ch8_msx_reactions "MSX reactions"</span>
<span class="hs" data-box="0.6889,0.8417,0.7441,0.8588">@ref quality_ref_ch9_age_heat "water age"</span>
<span class="hs" data-box="0.7486,0.8417,0.7781,0.8588">@ref quality_ref_ch9_age_heat "heat"</span>
<span class="hs" data-box="0.7826,0.8417,0.8327,0.8588">@ref quality_ref_ch11_planned "sediment"</span>
<span class="hs" data-box="0.6087,0.8636,0.7152,0.8806">@ref engine_manual_sect_TREATMENT "treatment functions"</span>
<span class="hs" data-box="0.0300,0.8310,0.3073,0.8523">@ref engine_manual_sect_INFLOWS "Inflows"</span>
<span class="hs" data-box="0.0360,0.8523,0.1271,0.8694">@ref engine_manual_sect_DWF "dry weather flow"</span>
<span class="hs" data-box="0.1316,0.8523,0.1868,0.8694">@ref hydrology_ref_ch7_rdii "RDII: RTK"</span>
<span class="hs" data-box="0.1913,0.8523,0.2722,0.8694">@ref hydrology_ref_ch7_rdii "RDII: IA decay"</span>
<span class="hs" data-box="0.0360,0.8742,0.1579,0.8912">@ref engine_manual_sect_INFLOWS "user · interface files"</span>
<span class="hs" data-box="0.1624,0.8742,0.2382,0.8912">@ref engine_manual_sect_CONTROLS "control rules"</span>
</div>

**Flow paths the network does not contain.** Overland routes — a road
acting as a channel, flow over an embankment, a flow path between two
otherwise unconnected catchments — exist in the terrain and nowhere in
the pipe topology.

**A flood extent.** The depth field over a real surface is the quantity
flood mapping needs. A ponded volume at a node is not one.

Several limitations should be noted. The method does not replace hydrology: unless
`RAINFALL_MODE` says otherwise the mesh receives the same rainfall the
subcatchments do, and both would deliver it (§9.8). It does not
infiltrate — the mesh has no soil column, and water on it leaves only by
flowing away, evaporating, or entering the network (§9.12). And its
momentum equation is an approximation of the full shallow-water
system: §9.2 states what is dropped and §9.10 measures what that
costs.

## 9.2 Governing equations

Depth-averaged mass conservation over a surface of bed elevation
\f$z(x,y)\f$ and free surface \f$\eta = z + h\f$, with unit-width discharge
\f$\mathbf{q} = h\mathbf{u}\f$ (m²/s):

| | | | |
|---|---|---|---|
| \f[\frac{\partial h}{\partial t} + \nabla \cdot \mathbf{q} = i - e + s\f] | Continuity | (9-1) | |

where \f$i\f$ is rainfall intensity, \f$e\f$ the evaporation rate and \f$s\f$ the
exchange with the 1D network, all as velocities normal to the surface.

Three momentum closures supply \f$\mathbf{q}\f$ for the same continuity
equation, selected by `[2D_OPTIONS] MOMENTUM_EQUATION`. They share one
time-stepping engine — the tiered local time stepping, the flux-active
set, the positivity share, the network coupling and the transport of
§9.5–§9.7 — and differ only in the face law that supplies the discharge
across each interior face and each boundary edge. The default is
`FULL_SWE` (§9.2.2). `LOCAL_INERTIAL`, the default before 6.0.0-alpha.4,
reproduces the marcher as it stood before September 2026 bit for bit; the
other two are dispatched by one branch per face firing and otherwise reuse
every array, ledger and rule of §9.5.

### 9.2.1 The local inertial closure

`MOMENTUM_EQUATION LOCAL_INERTIAL` selects the **local-inertial** (or
inertial-wave) approximation of Bates et al. (2010):

| | | | |
|---|---|---|---|
| \f[\frac{\partial \mathbf{q}}{\partial t} + g\,h\,\nabla\eta + \frac{g\,n^{2}\,\lvert\mathbf{q}\rvert\,\mathbf{q}}{h^{7/3}} = 0\f] | Momentum | (9-2) | |

with \f$g = 9.80665\f$ m/s² and \f$n\f$ Manning's roughness. Compared with the
full shallow-water momentum equation, the **convective acceleration term
\f$\nabla\cdot(\mathbf{q}\mathbf{q}/h)\f$ is dropped**. Everything else —
local acceleration, the pressure gradient written as a free-surface
slope, and bed friction — is retained.

This is the single most consequential modelling decision in the chapter,
and it is a deliberate one. Retaining \f$\partial\mathbf{q}/\partial t\f$ is
what separates (9-2) from the diffusive wave: the diffusive wave has no
inertia at all, so a flood front on a flat surface propagates at a speed
set by the numerical step rather than by the physics, and the scheme
becomes stiff exactly where floods are shallow. Dropping the convective
term is what separates (9-2) from the full system, and it costs the
Bernoulli terms: the scheme cannot represent a drawdown over a crest, a
stable hydraulic jump position, or a fully supercritical profile. §9.10
shows both effects measured against closed-form solutions.

The practical justification is that urban flood flows are dominated by
gravity and friction. Bates et al. (2010) and de Almeida and Bates
(2013) delimit the regime: the local-inertial approximation is accurate
for subcritical flows over gentle slopes and degrades progressively as
\f$Fr \to 1\f$. The Froude number of about 0.5 this manual uses as the
working limit is its own guide, not a figure from either paper. Flow that is
persistently supercritical, or where the momentum flux through a
contraction sets the answer, is outside it.

For steep faces the model would accelerate without bound, since nothing
in (9-2) limits the velocity a slope can generate. A Froude clamp
supplies that limit numerically (§9.5.1). The prognostic state is the
cell volume \f$V\f$ and one face-normal discharge \f$q_f\f$ per interior face;
the face law is (9-7)–(9-10).

### 9.2.2 The full shallow-water closure (`FULL_SWE`)

`MOMENTUM_EQUATION FULL_SWE` restores the convective term and solves the
shallow-water momentum equation in conservation form,

| | | | |
|---|---|---|---|
| \f[\frac{\partial \mathbf{q}}{\partial t} + \nabla\cdot\left( \frac{\mathbf{q}\,\mathbf{q}}{h} + \tfrac{1}{2}\,g\,h^{2}\,\mathbf{I} \right) = -\,g\,h\,\nabla z - \frac{g\,n^{2}\,\lvert\mathbf{q}\rvert\,\mathbf{q}}{h^{7/3}}\f] | Momentum, conservative form | (9-31) | |

which is (9-2) with the convective flux \f$\mathbf{q}\mathbf{q}/h\f$ kept and
the pressure gradient \f$g h \nabla\eta\f$ split into the hydrostatic
pressure flux \f$\nabla(\tfrac{1}{2} g h^{2})\f$ and the bed-slope source
\f$-g h \nabla z\f$. The prognostic state changes with the equation: each
cell carries its volume and a **cell momentum** \f$(hu, hv)\f$, and faces no
longer hold a prognostic discharge — they evaluate a Godunov flux from the
two adjacent cell states, after a hydrostatic reconstruction of the two
depths against the higher of the two beds (Audusse et al., 2004), with a
rotated HLLC Riemann solver (Toro, 2001) and a per-face bed-slope
correction that cancels the pressure flux exactly at rest. Manning
friction is applied per cell after the flux update, in the same
semi-implicit division the local-inertial face law uses, so it can only
shrink \f$\lvert\mathbf{q}\rvert\f$ and never reverse it (the stopping
condition of Liang and Marche, 2009, is satisfied by construction).
§9.5.10 gives the face flux step by step.

What the term buys is every phenomenon §9.2.1 said the default cannot
represent: transcritical control over a crest, a hydraulic jump held at
its Rankine–Hugoniot position, dam-break fronts at the right speed, the
Bernoulli drawdown of §9.10. The closure is valid at every Froude number
and needs no Froude clamp; `FROUDE_MAX` is not consulted.

What it costs is a smaller step and more work per face. First-order
Godunov with hydrostatic reconstruction is positivity-preserving at a
Courant number of one half on triangles and quadrilaterals, so
`CFL_NUMBER` is reduced to 0.5 with a notice when set higher, and the
Courant length is the isoperimetric \f$2A/P\f$ rather than the
operator-derived \f$L_{char}\f$ of (9-4); the \f$\beta\f$ share of (9-15)
remains as a backstop rather than the guarantee. On the SWASHES strips
of §9.10 the closure costs noticeably more than the default. Two
further switches belong to it:
`RECONSTRUCTION_ORDER 2` adds coupled MUSCL reconstruction of
\f$(\eta,h,u,v)\f$: a weighted least-squares fit of the surface (and,
away from shorelines, the velocity) to the connected wet neighbors, with
the depth taken as the limited surface less the cell's bed slope,
cell-centred shoreline velocity and, in global-step mode,
MUSCL-Hancock time stepping by default or SSP-RK2 under
`ORDER2_TIME_SCHEME RK2` (§9.5.6, §9.5.10). Under RK2, overland
transport rows keep second order in time: each stage carries them on
its own mass fluxes, upwind in space, and the two-stage step averages
them with the water.
`FRONT_REBUILD` (§9.5.7) is switched on
automatically, because a Godunov front outruns the fixed rebuild cadence.
The Kokkos plugin backends serve all three closures on triangle, quad
and mixed meshes, `FULL_SWE` at both reconstruction orders (§9.11.1).
At second order each stage of the two-stage step evaluates the junction
exchange law (§9.7) at the state the stage starts from and books half of
what it moved; node heads are held for the batch, so the exchange is
second order in time at held network state.

`FULL_SWE` keeps every property of §9.5: the lake at rest is exact —
the Audusse correction cancels the \f$\tfrac{1}{2} g h^{*2}\f$ pressure flux
face by face, including at walls, which contribute a mirror-state
Riemann flux — a dry higher neighbour is a wall, \f$\sum V\f$ closes to
round-off across tiers, and species ride the mass flux upwinded on the
contact wave. Measured on the SWASHES strips of §9.10 (relative
\f$L^{1}\f$ depth error, local-inertial in parentheses): Stoker wet dam break
0.7 % (6.5 %), 0.3 % at second order; Ritter dry dam break 1.7 % (13 %),
1.1 % at second order; subcritical bump 0.5 % (6.8 %); transcritical bump
4.4 % (27 %); bump with shock 7.3 % (12 %). The transcritical and shock
residuals are the 25-cell crest resolution of those decks — the 1D
finite-volume solver of @ref hydraulics_ref_ch8_finite_volume "Chapter 8"
sits at 7.5 % and 2.5 % on the same cases.

### 9.2.3 The diffusive-wave closure

`MOMENTUM_EQUATION DIFFUSIVE_WAVE` drops both accelerations, so the
momentum equation reduces to the quasi-steady Manning balance of the
free-surface slope (Hunter et al., 2005; the explicit diffusive wave of
LISFLOOD-FP):

| | | | |
|---|---|---|---|
| \f[\mathbf{q} = -\,\frac{h^{5/3}}{n}\,\frac{\nabla\eta}{\sqrt{\lvert\nabla\eta\rvert}}\f] | Momentum, diffusive wave | (9-32) | |

The prognostic state is the cell volume alone; a face discharge is
recomputed from the two adjacent surfaces at every firing and carries no
memory. Substituting (9-32) into (9-1) gives a nonlinear diffusion
equation, \f$\partial h/\partial t = \nabla\cdot(K\nabla\eta)\f$ with
\f$K = h^{5/3}/(n\sqrt{\lvert\nabla\eta\rvert})\f$, and that is both the
closure's merit and its cost. Steady uniform flow is exact, slow
floodplain inundation is well represented, and there is nothing to damp:
no \f$\theta\f$ blend and no Froude clamp are applied. But an explicit
integration of a diffusion equation is bounded by \f$\Delta t \le L^{2}/(4K)\f$
— the \f$\Delta x^{2}\f$ restriction that the local-inertial term of §9.2.1
exists to remove — and the conductance \f$K\f$ diverges on a flat surface,
the classic explicit diffusive-wave failure. §9.5.11 gives the face law
with its slope floor and the per-cell step bound. The closure is
affordable here only because the tiered local time stepping of §9.5.6
lets each cell pay its own step.

Table 9-2 summarizes the three closures and the retired spelling that
preceded `FULL_SWE`.

| Closure | Prognostic state | Face law | Valid regime | Cost | Status |
|---|---|---|---|---|---|
| `LOCAL_INERTIAL` | \f$V\f$ per cell, \f$q\f$ per face | de Almeida and Bates, (9-7)–(9-10) | \f$Fr \lesssim 0.5\f$: ponds, streets, floodplains | 1× | \status{Implemented} |
| `FULL_SWE` (default) | \f$V\f$, \f$hu\f$, \f$hv\f$ per cell | hydrostatic reconstruction (9-36), rotated HLLC (9-38), bed-slope correction (9-39), implicit friction per cell (9-40) | all Froude numbers: transcritical control, jumps, dam breaks, drawdown over crests | ≈ 2–3× (Courant ≤ ½ on \f$2A/P\f$, (9-41)); CPU marcher and Kokkos plugins | \status{Implemented} |
| `DIFFUSIVE_WAVE` | \f$V\f$ per cell | Manning quasi-steady balance (9-42) with a slope floor | slow floodplain inundation; steady uniform flow (exact) | \f$\Delta x^{2}\f$-bound steps (9-43), carried by the LTS tiers; CPU marcher and Kokkos plugins | \status{Implemented} |
| `ADVECTION YES` | as `LOCAL_INERTIAL` | (9-7) plus a staggered upwind convective term (Stelling and Duinmeijer, 2003) | — | — | \status{Retired} |

*Table 9-2 Momentum closures of the 2D marcher*

`ADVECTION YES` is the deprecated (2026-09-06) spelling of the
convective-term experiment that `FULL_SWE` superseded. A deck that still
carries it is accepted with a warning naming the replacement and keeps
the physics it asked for — the local-inertial law with the upwind
convective difference added to (9-7) on wet–wet faces — rather than being
remapped, so an old calibrated model does not change its answer silently.
New models should not use it.

<!-- FIGURE: hydraulics_ch9_closure_compare — the same SWASHES subcritical-bump strip under the three closures: free surface over the crest (flat under LOCAL_INERTIAL, the Bernoulli dip under FULL_SWE, flat under DIFFUSIVE_WAVE) against the analytic profile; inset the per-closure substep count -->

<!-- source: src/engine/2d/input/SectionHandlers2D.cpp:183-194,230-246; src/engine/2d/data/SolverOptions2D.hpp:195-226; src/engine/2d/solver/ExplicitInertialSolver.cpp:82-134,878-888,911-1003; src/engine/2d/solver/SweKernels.hpp:17-47,171-229,299-309; src/engine/2d/solver/DiffusiveKernels.hpp:17-39,60-81; src/engine/2d/solver/InertialKernels.hpp:268-299; src/engine/2d/solver/SurfaceSolverFactory.cpp:286-301; docs/manuals/reference/hydraulics/sections/Chapter9-TwoDimensional.md:1382-1419 (former §9.11a) -->

### 9.2.4 Optional rotating flow and Smagorinsky horizontal mixing

The full shallow-water solver accepts the following `[2D_OPTIONS]` keys, on the CPU and on the device plugins (§9.11.1). Defaults preserve the existing solver path.

| Key | Values and units | Default |
| --- | --- | --- |
| `CORIOLIS` | `OFF`, `LATITUDE`, `CONSTANT_F` | `OFF` |
| `CORIOLIS_LATITUDE` | Finite degrees north, −90 to 90; required in latitude mode | Unset |
| `CORIOLIS_F` | Finite signed s⁻¹; required in direct-parameter mode | Unset |
| `TURBULENCE_MODEL` | `NONE`, `SMAGORINSKY`, `MIXING_LENGTH` | `NONE` |
| `SMAGORINSKY_CS` | Finite nonnegative dimensionless value | 0.10 |
| `EDDY_VISCOSITY_BACKGROUND` | Finite nonnegative m²/s; inactive with `NONE` | 0 |
| `MIXING_LENGTH_COEFFICIENT` | Finite nonnegative dimensionless value; active only with `MIXING_LENGTH` | 0.5 |

`UNSET` clears either optional Coriolis input through the extended option API. Inactive values can remain authored; the active mode selects the parameter. The input writer omits default process switches and preserves authored parameters. Generic extended-option access also makes the controls available to programmatic clients without changing C ABI option structures.

Qualification is limited to `FULL_SWE`, `LTS_TIERS 1`, first-order or second-order reconstruction, on the CPU marcher and the Kokkos plugins (OpenMP, CUDA, HIP, SYCL), which run the same operators (§9.11.1). Unsupported momentum modes and coupled surface/source profiles produce a diagnostic. Inertial and diffusive-wave closures do not acquire these processes implicitly.

In a right-handed horizontal frame, Coriolis adds `(f hv, -f hu)` to the two momentum equations, with `f = 2 Ω sin(latitude)` and `Ω = 7.2921158553 × 10⁻⁵ s⁻¹`. Exact local momentum rotations are symmetrically composed around the hydrodynamic step. Isolated rotation preserves kinetic energy up to floating-point roundoff. This source integration is not a claim of exact geostrophic well-balancing; rotating pressure equilibria must be checked for convergence.

For Smagorinsky, `Δ = sqrt(A)`, `νt = ν0 + (Cs Δ)² |S|`, and

`|S| = sqrt(2 ux² + 2 vy² + (uy + vx)²)`.

Here `ν0` is `EDDY_VISCOSITY_BACKGROUND`, a constant horizontal eddy viscosity. With `Cs = 0` it gives constant-viscosity mixing; under Froude similarity a physically equivalent value scales as length^1.5, so one value does not transfer between model scales.

`TURBULENCE_MODEL MIXING_LENGTH` uses the same stress operator with a shear-based mixing length: `νt = ν0 + l² |ω|` with `l = min(c h, κ d)`, where `h` is the cell depth, `c` is `MIXING_LENGTH_COEFFICIENT`, `κ = 0.41`, `d` is the distance from the cell centroid to the nearest mesh boundary edge and `|ω| = |vx − uy|` uses the same least-squares gradients as `|S|`.

- **Depth scale.** A horizontal mixing length tied to depth follows Stansby (2003), whose horizontal length is a multiple of the vertical mixing length; in depth-averaged form this is about half the depth (Stansby 2006), the default `c = 0.5`.
- **Vorticity.** Mixing-length theory acts on shear. Using `|ω|` instead of `|S|` gives no eddy viscosity in irrotational strain, such as converging flow into a contraction, and keeps it in shear layers and curved jumps. A strain-based depth length put up to several m²/s of viscosity into a deep reservoir and its outlet during UK Test 6A development.
- **Boundary cap.** `κ d` limits the length near walls, as in common depth-averaged mixing-length models. Here `d` is measured to every exterior edge, including open boundaries; there the cap only acts within about `c h/κ` (≈ 1.2 depths) of the edge.
- **Mesh dependence.** `νt` depends on depth, distance and the flow, not on cell size, so refining a mesh converges toward a fixed eddy viscosity. The Smagorinsky value falls with cell area.

The model has no transported state and no bed-generated term. It is intended for shallow flows, where horizontal eddies are limited by depth.

The added term is the conservative depth-integrated stress divergence `div(2 h νt S)`. Unrestricted least-squares velocity gradients are separate from shock-limited MUSCL reconstruction. Shared-face gradients include an over-relaxed normal correction reproducing the centroid velocity difference on nonorthogonal cells. Face coefficients use interpolated cell viscosity, connected wet depth and conveyance. Each face transfers equal/opposite momentum; dry sills, holes and zero-conveyance edges transmit no turbulent momentum. Rank-deficient corner gradients borrow a connected complete stencil where available. Otherwise their cell gradient remains zero. Walls and open boundaries have zero turbulent traction; no wall-friction or wall-damping model is included.

The mixing operator is integrated with SSP-RK2 at fixed water storage inside symmetric source splitting. Its timestep uses absolute row sums of the reconstructed face operator, including cross stresses. Nonlinear stage coefficients are reevaluated; a tighter bound or increasing kinetic energy retries the unpublished momentum substep. Viscosity is never clipped to meet a desired timestep. A mesh/state for which no dissipative admissible substep can be found is refused. Both stage checks and energy checks are necessary: conservation alone does not prove a skew-mesh stress discretization is accurate or dissipative.

Each step mixes for half its length before the hydrodynamic step and half after it. The first half changes velocities, so the wave limit is checked again on the mixed state. The step starts 10⁻⁵ below the wave limit, which leaves room for the usual change. If the mixed state still misses the limit, the step is reduced to the limit that state allows and the first half is repeated from the beginning state; only a second miss halves the step. The *2D Solver Statistics* block of the report counts the accepted mixing sub-steps, repeated halves included, and the retries (§9.9).

The optional global mode includes all cells in the schedule. As in every `FULL_SWE` run, exterior Riemann states are evaluated at the same beginning-of-stage time as interior states (§9.6). This prevents boundary splitting from generating a nonuniform flow in the uniform inertial-oscillation test.

`REPORT_2D_VARIABLES TURBULENCE` adds `Mesh2_face_eddy_viscosity` (m²/s) and `Mesh2_face_strain_rate` (s⁻¹) when mixing is enabled. They are computed from the accepted reported state. Root attributes record the effective `f`, turbulence model, the Smagorinsky coefficient and filter or the mixing-length coefficient, and the background viscosity (`eddy_viscosity_background_m2ps`). Optional-process reported velocity comes from accepted cell momentum; edge fluxes continue to represent hydraulic transfers and boundary window means. No plugin snapshot or C ABI structure is enlarged by this output extension.

A depth-averaged closure does not resolve vertical turbulence, nonhydrostatic pressure or three-dimensional obstacle wakes. Bed-generated mixing, dynamic Smagorinsky, scalar turbulent diffusivity and wall damping are separate future closures. Suggested coefficient sensitivity is 0.05, 0.10 and 0.20; mesh and timestep convergence remain necessary. Adding mixing does not automatically resolve the UK Test 6 gauge discrepancy.

### 9.2.5 Surface wind stress {#hydraulics_ref_wind_stress}

Wind over open water drags the surface along. In shallow bays, lakes and
flooded floodplains the drag tilts the water surface (wind setup), drives
circulation and carries whatever the water carries. `WIND_STRESS YES`
adds that drag to the momentum equation of `FULL_SWE` (9-31) and of
`LOCAL_INERTIAL` (9-2) as a surface stress divided by the water density:

| | | | |
|---|---|---|---|
| \f[\frac{\partial \mathbf{q}}{\partial t} + \cdots = \cdots + r(h)\,\mathbf{k}, \qquad \mathbf{k} = \frac{\boldsymbol{\tau}_{s}}{\rho_{w}}\f] | Wind source | (9-46) | |

where \f$\mathbf{k}\f$ (m²/s²) is the kinematic surface stress and
\f$r(h)\f$ the depth ramp of (9-49). The stress follows the standard bulk
formula on the 10 m wind vector \f$\mathbf{W}\f$:

| | | | |
|---|---|---|---|
| \f[\boldsymbol{\tau}_{s} = \rho_{a}\,C_{d}(\lvert\mathbf{W}\rvert)\,\lvert\mathbf{W}\rvert\,\mathbf{W}\f] | Bulk stress | (9-47) | |

with air density \f$\rho_a\f$ (`WIND_AIR_DENSITY`) and water density
\f$\rho_w\f$ (`WIND_WATER_DENSITY`; the default 1025 kg/m³ is sea water,
1000 suits fresh water). `WIND_DRAG CONSTANT` takes \f$C_d\f$ from
`WIND_CD`. The default, `WIND_DRAG WU1982`, is the linear fit of Wu (1982)
over measurements from breeze to hurricane, capped:

| | | | |
|---|---|---|---|
| \f[C_{d} = \min\left[ (0.8 + 0.065\,\lvert\mathbf{W}\rvert)\times10^{-3},\ C_{d,\max} \right], \quad \lvert\mathbf{W}\rvert \text{ in m/s}\f] | Drag law | (9-48) | |

Wu's fit grows without bound; \f$C_{d,\max}\f$ (`WIND_CD_MAX`, default
\f$2.5\times10^{-3}\f$, reached at about 26 m/s) stops it. The cap is a
judgement, not a law: dropsonde profiles in hurricanes show the drag
coefficient levelling off and then falling above about 33 m/s (Powell et
al., 2003), so in tropical-cyclone winds (9-48) with the cap still
over-states the stress. Models of such winds should lower
`WIND_CD_MAX` or use a drag law fitted to those data.

**Depth ramp.** The source per unit volume is \f$\mathbf{k}/h\f$, which grows
without bound as a film thins, and wind pushing a wetting front across
dry ground is not what (9-47) describes. The source is therefore scaled by

| | | | |
|---|---|---|---|
| \f[r(h) = \min\left[1,\ \max\left(0,\ \frac{h - h_{dry}}{h_{wind} - h_{dry}}\right)\right]\f] | Depth ramp | (9-49) | |

with \f$h_{dry}\f$ = `DRY_DEPTH` (§9.5.9) and \f$h_{wind}\f$ =
`WIND_MIN_DEPTH` (default 0.10 m). \f$h\f$ is the cell depth under
`FULL_SWE` and the face flow depth \f$h_f\f$ (§9.5.2) under
`LOCAL_INERTIAL`. The ramp is a numerical safeguard with no basis in the
literature; it keeps thin films stable and changes nothing in water deeper
than \f$h_{wind}\f$.

**Direction and frame.** `WIND_DIRECTION_SERIES` gives the meteorological
direction the wind blows **from**, in degrees clockwise from north
(270 is a westerly, which pushes water east). The wind vector is

| | | | |
|---|---|---|---|
| \f[\mathbf{W} = -\,U\,(\sin\theta,\ \cos\theta), \qquad U = f_{u}\,U_{series}\f] | Wind vector | (9-50) | |

in the mesh's own \f$(x, y)\f$ frame, with \f$f_u\f$ the conversion of
`WIND_SPEED_UNITS` to m/s. North is taken as mesh \f$+y\f$, that is grid
north: for projected coordinates the angle between grid and true north
(the grid convergence, under about 2° in most state plane zones) is
ignored. Between two records the direction is interpolated on the shorter
arc, so 350° to 10° passes through north, not south; a series written
unwrapped (350° to 370°) gives the same result.

**Timing.** Both series are read at the midpoint of each coupling step
(§9.7.3), and the resulting \f$\mathbf{k}\f$ is held over the whole 2D
advance, every local-time-stepping tier included (§9.5.6). Wind records
are usually hourly and the coupling step is the 1D routing step, so the
hold costs nothing measurable.

**Uniform or per cell.** From the series, \f$\mathbf{k}\f$ is the same in
every cell. A program can instead force a 10 m wind (m/s, toward mesh
\f$+x\f$ and \f$+y\f$) on every cell, or on a list of cells, through
`swmm_2d_force_wind_bulk`, which works like `swmm_2d_force_rainfall_bulk`:
the forced wind replaces the series wind or is added to it as a vector,
for one routing window or until it is cleared, and the drag law is applied
cell by cell. Both series may be left unset; the wind is then calm wherever
it is not forced. `AMR DYNAMIC` refuses the call, as it does every per-cell
forcing. `swmm_2d_get_wind_stress_bulk` reads back the per-cell
\f$\mathbf{k}\f$ before the ramp.

**Where the source enters.** Under `FULL_SWE` the cell momentum update
adds \f$r(h)\,\mathbf{k}_i\,\Delta t_c\f$ after the face fluxes and before
the semi-implicit friction division, so the bed friction balances the
stress in the same stable solve, and the MUSCL–Hancock predictor of
§9.5.10 adds the same source over its half step. Under `LOCAL_INERTIAL`
the source joins the face law (9-7) projected on the centroid chord, for
the reason given in §9.5.3. `DIFFUSIVE_WAVE` carries no momentum and is
refused with `WIND_STRESS YES`. Boundary edges keep their own laws and
get no source; the cells beside them do. Only the CPU marcher implements
the source, so the backend factory serves the CPU marcher whenever
`WIND_STRESS` is on (§9.11.1).

| Key | Values and units | Default |
| --- | --- | --- |
| `WIND_STRESS` | `YES`, `NO` | `NO` |
| `WIND_SPEED_SERIES` | `[TIMESERIES]` name; 10 m wind speed in `WIND_SPEED_UNITS` | Unset; name both series or neither |
| `WIND_DIRECTION_SERIES` | `[TIMESERIES]` name; FROM bearing, degrees clockwise from grid north | Unset; name both series or neither |
| `WIND_SPEED_UNITS` | `MPS`, `KNOTS`, `MPH`, `FPS`, `KPH` | `MPS` |
| `WIND_DRAG` | `WU1982`, `CONSTANT` | `WU1982` |
| `WIND_CD` | Finite nonnegative dimensionless value; `CONSTANT` only | 0.0013 |
| `WIND_CD_MAX` | Finite nonnegative dimensionless value; cap on `WU1982` | 0.0025 |
| `WIND_MIN_DEPTH` | Finite nonnegative m; full stress from this depth | 0.10 |
| `WIND_AIR_DENSITY` | Finite nonnegative kg/m³ | 1.225 |
| `WIND_WATER_DENSITY` | Finite positive kg/m³ | 1025 |

*Table 9-7 The `WIND_*` keys of `[2D_OPTIONS]`*

A model without `WIND_STRESS` runs bit for bit as before. The keys are
written by the input and GeoPackage writers only when the stress is on,
are reached through the generic extended-option API, take no part in a
units change (the speed series keeps its own units), and are part of the
checkpoint options profile, so restoring a checkpoint under different
wind settings is refused. Forced wind is saved in a checkpoint as forced
rainfall is. The assumptions behind (9-46)–(9-50) are listed in §9.12; §9.10.3
checks the balance against the exact closed-basin setup.

## 9.3 The computational mesh

Unlike the internal discretization of
@ref hydraulics_ref_ch8_finite_volume "Chapter 8", the mesh is an
explicit part of the model. Its cells appear in results, carry per-cell parameters,
and are addressable by the API.

Cells are triangles, listed in `[2D_TRIANGLES]` by three vertex indices
from `[2D_VERTICES]`, with Manning's \f$n\f$ and an optional initial depth
per cell:

```
[2D_VERTICES]
;;X          Y          Z        [TAG]

[2D_TRIANGLES]
;;V1  V2  V3  MANNINGS_N  [INIT_DEPTH]  [TAG]
```

Bed elevation is carried at the **vertices**. A cell's centroid
elevation \f$z_c\f$ is the mean of its three vertex elevations, so the cell
bed is the plane through them — a fact the closure of §9.4 uses
directly. Nothing in the solver reads a cell-constant bed.

Edge–neighbour adjacency is built by hashing each triangle's three
sorted vertex pairs: an edge claimed twice is interior and the two
triangles become neighbours; an edge claimed once is a domain boundary
and carries a boundary condition (§9.6). The convention throughout is
that **local edge \f$e\f$ is opposite vertex \f$e\f$**, so its endpoints are the
triangle's other two vertices. Both incident cells of an interior edge
therefore compute the same endpoint elevations, which is what makes the
face depth of §9.5.2 antisymmetric and the flux conservative.

Interior edges are then enumerated once each as **unique faces**, with
the left cell \f$L\f$, the right cell \f$R\f$, the edge length \f$\xi\f$, the
outward normal of \f$L\f$'s slot (which points \f$L \to R\f$), the edge midpoint,
and the face-normal centroid separation

| | | | |
|---|---|---|---|
| \f[d_{n} = \max\left( \lvert (\mathbf{x}_{R} - \mathbf{x}_{L})\cdot\hat{\mathbf{n}} \rvert,\ 0.3\,\lvert \mathbf{x}_{R} - \mathbf{x}_{L}\rvert \right)\f] | | (9-3) | |

The floor keeps a near-degenerate sliver — where the centroid chord is
nearly parallel to the shared edge — from producing an unbounded
surface slope. Face roughness is the mean of the two cells' \f$n\f$.

Each cell also carries a characteristic length derived from the discrete
operator rather than from geometry, for the time-step bound of §9.5.5:

| | | | |
|---|---|---|---|
| \f[L_{char} = \sqrt{\frac{2A}{\sum_{f} \xi_{f}/d_{n,f}}}\f] | | (9-4) | |

A cell none of whose edges is an interior face has an empty sum in
(9-4) and keeps the altitude proxy \f$2A/\xi_{max}\f$ instead; such a cell
carries no interior flux until a neighbouring face opens, so the proxy
never governs a coupled update.

**Every quantity above is planimetric.** Areas, lengths and normals are
computed in plan rather than on the sloped surface. On terrain steep enough for
that distinction to matter the shallow-water equations are themselves
the wrong model, so this is a consistent rather than an incidental
choice.

Per-edge conveyance factors in \f$[0,1]\f$ may be attached with
`[2D_EDGE_CONVEYANCE]`, multiplying the flux across that edge — the
transmissivity \f$\psi\f$ of the integral-porosity shallow-water literature
(Sanders et al., 2008; Bruwier et al., 2017), used to represent
sub-grid obstructions such as walls and fences without meshing them.
Values are mirrored onto both slots of an interior edge, so the
restriction stays symmetric and the flux stays conservative. Under
`FULL_SWE` the factor is the open share of the edge: the rest of the
edge is a wall to each side (§9.5.10), so still water stays still at
any factor.

Initial conditions come from `INIT_DEPTH` in `[2D_TRIANGLES]` (a depth
in mesh units, converted to a cell volume through the closure of §9.4)
and optionally `[2D_INITIAL_VELOCITY]`, which seeds face momentum from
the cell velocities. Without the latter a model can only start from
rest, which excludes solutions such as Thacker's oscillating basins
whose initial state has \f$\mathbf{u} \neq 0\f$.

A cell's initial state can instead be given as a water-surface elevation
in the optional `[2D_INITIAL_HGL]` section:

```
[2D_INITIAL_HGL]
;;CELL  HGL
*       12.50
1042    13.10
```

`HGL` is an absolute elevation in mesh units on the `[2D_VERTICES]` Z
datum. `CELL` is a cell index, or `*` for every cell; rows apply in file
order, so a `*` row followed by cell rows sets a level pool with local
overrides. The section must follow the cell sections it refers to; when
the mesh is in a `[2D_MESH_FILE]`, it goes in that file. A
cell with an HGL ignores its `INIT_DEPTH`. At
initialization the elevation is converted to a cell volume through the
closure of §9.4 and clamped at the cell invert: an HGL at or below the
bed (the lowest vertex under `VFR`, the centroid bed under `FLAT`)
starts the cell dry. A warning is issued when the HGL leaves every cell
it is prescribed for dry, which usually means a datum or unit mismatch.
A coupled 1D node is not initialized from the 2D level; give it a
matching initial depth to avoid an exchange in the first step.

For a finite local mesh bed, `[2D_INITIAL_BED_QUALITY]` seeds the bed
porewater separately from the overland water. It uses the same `*`, `TAG`
and one-based `CELL` scopes and `* < TAG < CELL` precedence as
`[2D_INITIAL_QUALITY]`; each concentration is multiplied by that cell's
bed pore volume (area × bed thickness × porosity). Pollutants use their
declared concentration units, and `__WATER_AGE__` is authored in hours.
This section requires coupled heat with `BED_HEAT_MODEL LOCAL_STORAGE`.
Temperature remains owned by the heat state. For groundwater-owned
`GROUND_COLUMN` porewater, seed `SAT` or `UNSAT` through
`[GW_INITIAL_QUALITY]` instead.

### 9.3.1 Quadrilateral cells

The mesh may mix triangles with convex quadrilaterals. Quads are listed
in `[2D_QUADS]` after every triangle, by four vertex indices in cyclic
order (either orientation — the builder orients every edge normal
outward from the centroid), with the same roughness, initial-depth and
tag columns as `[2D_TRIANGLES]`:

```
[2D_QUADS]
;;V1  V2  V3  V4  MANNINGS_N  [INIT_DEPTH]  [TAG]
```

**Cells are numbered triangles first, then quads**, each in file order:
the \f$j\f$-th quad row is cell \f$n_{tri} + j\f$. Every cell-addressed
section — `[2D_BOUNDARY_CONDITIONS]`, `[2D_BOUNDARY_QUALITY]`,
`[2D_INITIAL_VELOCITY]`, `[2D_INITIAL_HGL]`, `[2D_TRIANGLE_NODE_MAP]`, `[2D_INFILTRATION]` —
uses this unified index, and their column headers keep the word `TRI`. A
`[2D_TRIANGLES]` row appearing after a `[2D_QUADS]` row is a parse error,
which is what keeps the numbering unambiguous. A non-convex or
self-intersecting quad fails mesh validation with the cell index and
vertex list; the GUI mesher must never emit one.

Every per-cell and per-edge array is padded to four slots per cell
(`kMaxCellVerts`), so slot \f$4t + k\f$ addresses local edge \f$k\f$ of cell
\f$t\f$ whatever its vertex count \f$n_v\f$; a padding slot has zero geometry
and a neighbour index of \f$-2\f$, so a stray read is inert. **Local edge
\f$k\f$ has endpoints \f$v_{(k+1) \bmod n_v}\f$ and \f$v_{(k+2) \bmod n_v}\f$.** For
a triangle this is exactly the opposite-vertex rule of §9.3, so every
existing `TRI EDGE` row keeps its meaning; for a quad it is a fixed
rotation of the natural numbering — edge 0 is \f$(v_2, v_3)\f$, edge 1
\f$(v_3, v_4)\f$, edge 2 \f$(v_4, v_1)\f$ and edge 3 \f$(v_1, v_2)\f$ — and the
`EDGE` column of a boundary row ranges 0..3. The adjacency hash of §9.3
is unchanged: an edge claimed twice is interior whichever shapes claim
it, and a face between a triangle and a quad is an ordinary face. All
of the face kernels — the three closures of §9.2, the positivity share,
the transport — see only \f$(h_f, S, n_f, \xi, 1/d_n)\f$ and carry no
shape branch.

Three quantities need care on a quad. Its **area** is the shoelace
area, computed as the sum of the two sub-triangles \f$(v_0, v_1, v_2)\f$ and
\f$(v_0, v_2, v_3)\f$. Its **centroid** is the area-weighted centroid of
those two sub-triangles — a property of the polygon, independent of
which diagonal is used — and not the vertex mean, which is not the
centroid of a skewed quad and would bias the Perot arms of (9-16) and
the ghost-cell distance of §9.6. Its **mean bed** \f$z_c\f$, used by the
`FLAT` closure, is the mean of the four vertex elevations. The
centroid-to-edge distance that a triangle's stage boundary wrote as
\f$2A/(3L)\f$ is generalized to the normal distance from the centroid to
the edge midpoint,

| | | | |
|---|---|---|---|
| \f[d_{e} = (\mathbf{m}_{e} - \mathbf{x}_{c})\cdot\hat{\mathbf{n}}_{e}\f] | | (9-33) | |

which equals \f$2A/(3L)\f$ for a triangle (that expression *is* the
centroid-to-edge distance) and is exact for a quad; the triangle
expression is retained verbatim in the solver so an all-triangle mesh
stays bit-identical. Two other constants scale with the vertex count:
the positivity share of (9-15) becomes \f$\beta/n_v\f$ per exporting face,
since a cell's at most \f$n_v\f$ outgoing faces may take at most \f$\beta V\f$
in total, and a quad none of whose edges is an interior face keeps
\f$L_{char} = 2\min_k d_{e,k}\f$ instead of the altitude proxy (which is
\f$\Delta x\f$ for a square and conservative for a skewed cell). The
isoperimetric length \f$2A/P\f$ that bounds the `FULL_SWE` step (§9.5.10)
is computed over all \f$n_v\f$ edges.

Under `CELL_CLOSURE VFR` a quad uses the two-plane storage model of
§9.4.2. Results of a mixed mesh are written as UGRID mixed topology —
`Mesh2_face_nodes [nFace, 4]` with `_FillValue = -1`, plus a
`Mesh2_face_nv` vertex-count array — and the edge datasets and the bulk
C-API edge arrays use stride 4; an all-triangle mesh keeps the
`[nFace, 3]`, stride-3 layout byte for byte. The Kokkos plugin backends
serve mixed meshes with the same closures as the CPU marcher (§9.11.1).

<!-- figure spec: a quad beside a triangle sharing one face: local edge numbering k = 0..3 with endpoints v[(k+1)%nv], v[(k+2)%nv]; the padded slot layout 4t + k with the unused fourth slot of the triangle greyed; the centroid-to-edge normal distance d_e of (9-33) drawn for both cells -->
![Figure 9-2](figures/png/hydraulics_ch9_mesh_stencil.png)

*Figure 9-2 A quadrilateral and a triangle sharing a face: local edge numbering, the padded slot layout and the centroid-to-edge distance*

<!-- source: plans/2D_TRI_QUAD_MESH_PLAN_2026-09-06.md §2.1,§2.3,§2.4,§2.5; plans/2D_INPUT_FORMAT_SPEC.md:140-152; src/engine/2d/mesh/MeshBuilder.cpp:21-27,82-115,117-176,179-233; src/engine/2d/solver/InertialEdges.cpp:112-147; src/engine/2d/solver/ExplicitInertialSolver.cpp:916-921,1552-1560; src/engine/2d/input/SectionHandlers2D.cpp:870-877; src/engine/2d/solver/SurfaceSolverFactory.cpp:286-301; docs/manuals/reference/hydraulics/sections/Chapter9-TwoDimensional.md:1421-1441 (former §9.11b) -->

## 9.4 Volume–free-surface closure

The conserved variable is cell **volume** \f$V\f$ rather than depth. Depth follows
as the cell-mean \f$\bar{h} = V/A\f$. The closure is the relation that
recovers a free-surface elevation \f$\eta\f$ from that volume, and it is
where a triangular mesh with sloping cell beds differs sharply from a
raster of flat cells.

`CELL_CLOSURE FLAT` (the default) uses

| | | | |
|---|---|---|---|
| \f[\eta = z_{c} + \bar{h}\f] | | (9-5) | |

which is exact for a fully wetted cell and wrong for a partially wet
one. On a cell whose bed spans a slope or a step, spreading the water
uniformly over the whole cell raises the computed surface above the true
waterline — by up to two-thirds of the cell's relief. That error is a
head, and a head drives flux: the classic symptom is thin films creeping
*uphill* at a shoreline, and a lake at rest that is not a steady state
where it meets the bank.

`CELL_CLOSURE VFR` uses the exact stage–storage relation of the plane
bed through the cell's three vertex elevations — the volume/free-surface
relationships of Begnudelli and Sanders (2006, 2007). With sorted
elevations \f$z_1 \le z_2 \le z_3\f$ and \f$\bar{z} = (z_1+z_2+z_3)/3\f$:

| | | | |
|---|---|---|---|
| \f[\bar{h}(\eta) = \frac{(\eta - z_{1})^{3}}{3(z_{2}-z_{1})(z_{3}-z_{1})}\f] | \f$z_{1} < \eta \le z_{2}\f$ | (9-6a) | |
| \f[\bar{h}(\eta) = (\eta - \bar{z}) + \frac{(z_{3}-\eta)^{3}}{3(z_{3}-z_{1})(z_{3}-z_{2})}\f] | \f$z_{2} < \eta \le z_{3}\f$ | (9-6b) | |
| \f[\bar{h}(\eta) = \eta - \bar{z}\f] | \f$\eta \ge z_{3}\f$ | (9-6c) | |

The solver needs the inverse \f$\eta(\bar{h})\f$. On the lower branch it is
a closed-form cube root; on the upper branch a safeguarded Newton
iteration bracketed by \f$[z_2, z_3]\f$, which converges unconditionally
because \f$d\bar{h}/d\eta = A_{wet}/A > 0\f$ there. Note that (9-6c) is
identical to the flat closure (9-5), since \f$z_c = \bar{z}\f$ — the two
closures differ only on partially wet cells, which is precisely the
claim.

As a cell dries, \f$d\eta/dV = 1/A_{wet}\f$ diverges. `VFR_MIN_WET_FRAC`
(\f$\varepsilon\f$, default 0.01) bounds it by continuing the exact relation
below wetted fraction \f$\varepsilon\f$ along its tangent line, keeping the
closure \f$C^1\f$ and monotone with \f$d\eta/dV \le 1/(\varepsilon A)\f$. The
regularized forward and inverse relations are exact inverses of each
other for the same \f$\varepsilon\f$, so seeding a state from heads and
reading it back as volumes round-trips.

**VFR is correct and is not the default.** It restores the C-property at
shorelines and removes the uphill-creep artifact, but in doing so it
resolves a wetting and drying front that the flat closure freezes out —
measured at three to eight times more solver substeps. For deep urban
flooding, where partially wet cells are a thin fringe around a large
wetted area, the flat closure is both faster and adequate. For shallow
sheet flow on gentle slopes, where most cells are partially wet, VFR is
the right choice and the cost is the price of the answer. Under
`LOCAL_INERTIAL` and `DIFFUSIVE_WAVE`, pair it with
`FACE_RECONSTRUCTION VFR_FACE` (§9.5.2); the two halves address the same
artifact from the cell side and the face side. `FULL_SWE` does not read
that option.

### 9.4.1 The closure algorithm as implemented

The relations (9-6) are evaluated by a single header-only routine
shared by the serial marcher, the boundary path and the GPU kernels, so
every backend reconstructs the identical surface. Three auxiliary
quantities appear. The wetted-area fraction of the planar bed —
which is also \f$d\bar{h}/d\eta\f$ — with sorted elevations
\f$z_1 \le z_2 \le z_3\f$ and relief \f$R = z_3 - z_1\f$:

| | | | |
|---|---|---|---|
| \f[w(\eta) = \frac{(\eta - z_{1})^{2}}{(z_{2}-z_{1})\,R}\f] | \f$z_{1} < \eta \le z_{2}\f$ | (9-20a) | |
| \f[w(\eta) = 1 - \frac{(z_{3} - \eta)^{2}}{R\,(z_{3}-z_{2})}\f] | \f$z_{2} < \eta < z_{3}\f$ | (9-20b) | |

with \f$w = 0\f$ below \f$z_1\f$ and \f$w = 1\f$ above \f$z_3\f$. The stage at which
the wetted fraction equals the regularization floor \f$\varepsilon\f$:

| | | | |
|---|---|---|---|
| \f[\eta_{s} = z_{1} + \sqrt{\varepsilon\,(z_{2}-z_{1})\,R}\f] | \f$\varepsilon \le (z_{2}-z_{1})/R\f$ | (9-21a) | |
| \f[\eta_{s} = z_{3} - \sqrt{(1-\varepsilon)\,R\,(z_{3}-z_{2})}\f] | otherwise | (9-21b) | |

Below the switch depth \f$\bar{h}_s = \bar{h}(\eta_s)\f$ from (9-6) the
inverse continues along the tangent line,

| | | | |
|---|---|---|---|
| \f[\eta(\bar{h}) = \eta_{s} - \frac{\bar{h}_{s} - \bar{h}}{\varepsilon}\f] | \f$\bar{h} \le \bar{h}_{s}\f$ | (9-22) | |

and on the lower branch it is closed-form,

| | | | |
|---|---|---|---|
| \f[\eta = z_{1} + \left\lbrack 3\,\bar{h}\,(z_{2}-z_{1})\,R \right\rbrack^{1/3}\f] | \f$\bar{h} \le (z_{2}-z_{1})^{2}/(3R)\f$ | (9-23) | |

The inverse \f$\eta(V)\f$ is evaluated by the following case ladder, in
this order:

1. Compute \f$\bar{h} = \max(V, 0)/A\f$ and sort the three vertex
   elevations in place.
2. **Flat cell.** \f$R < 10^{-9}\f$ m: the flat closure (9-5) is exact —
   \f$\eta = \bar{z} + \max(\bar{h}, 0)\f$.
3. **Fully wet.** \f$\bar{h} \ge z_3 - \bar{z}\f$: \f$\eta = \bar{z} + \bar{h}\f$,
   again identical to (9-5). This case is tested before the
   \f$\varepsilon\f$-tail because it dominates in deep water and the two
   branches never overlap — the fully-wet threshold always exceeds
   \f$\bar{h}_s\f$.
4. **Regularized tail.** \f$\varepsilon > 0\f$ and \f$\bar{h} \le \bar{h}_s\f$:
   the tangent line (9-22). With \f$\varepsilon = 0\f$ — the exact
   relation, used by the rendering reconstruction — a dry cell returns
   \f$\eta = z_1\f$ instead.
5. **Lower branch.** \f$\bar{h} \le (z_2 - z_1)^2/(3R)\f$: the cube root
   (9-23). When \f$z_2 = z_1\f$ to rounding this bound is zero and the
   branch is never selected.
6. **Degenerate upper interval.** \f$z_3 - z_2 < 10^{-9}\f$ m:
   \f$\eta = \bar{z} + \bar{h}\f$, so a one-ulp sliver never reaches the
   divisions of the Newton branch.
7. **Upper branch.** Safeguarded Newton on the bracket \f$[z_2, z_3]\f$
   for (9-6b), starting from the flat-closure guess
   \f$\eta = \bar{z} + \bar{h}\f$, with derivative
   \f$d\bar{h}/d\eta = 1 - (z_3-\eta)^2/(R(z_3-z_2)) = A_{wet}/A > 0\f$.
   Any Newton step leaving the bracket is replaced by bisection;
   iteration stops at \f$\lvert\Delta\eta\rvert < 10^{-12}(1 + R)\f$, with
   a 64-iteration cap that is never reached in practice.

The forward relation \f$\bar{h}(\eta)\f$ applies the same regularization —
exact above \f$\eta_s\f$, the tangent below, floored at zero — so forward
and inverse are exact inverses for the same \f$\varepsilon\f$ and
head-seeded and volume-seeded states round-trip. A dry cell's head
under VFR is seeded at \f$\eta(0) = \eta_s - \bar{h}_s/\varepsilon \in (z_1, \eta_s)\f$, the value the closure itself returns at \f$V = 0\f$, so
that seeding the head back through the forward relation reproduces
exactly zero volume. Figure 9-5 (§9.5.9) sketches the wetting cases.

Implementation: the closure lives in `src/engine/2d/mesh/VfrClosure.hpp`
— @ref openswmm::twoD::vfrSort3, @ref openswmm::twoD::vfrWetFraction,
@ref openswmm::twoD::vfrStageAtWetFraction,
@ref openswmm::twoD::vfrMeanDepthFromEtaExact,
@ref openswmm::twoD::vfrMeanDepthFromEta,
@ref openswmm::twoD::vfrEtaFromMeanDepth and
@ref openswmm::twoD::vfrDryEta. The solver enters through
@ref openswmm::twoD::inertial::etaDepthScalar and
@ref openswmm::twoD::inertial::volumeFromEtaScalar in
`src/engine/2d/solver/InertialKernels.hpp`, whose `FLAT` branch is
(9-5); the flat-relief guard is `kVfrFlatRelief` (\f$10^{-9}\f$ m).

### 9.4.2 The two-plane VFR closure of a quadrilateral

Four vertices do not in general lie on a plane, so the planar-bed
relations (9-6) do not apply to a quad directly. Begnudelli and Sanders
(2007) budget the storage of a quadrilateral cell by splitting it along
one diagonal into two planar sub-triangles, and their piecewise cubic,
quadratic and linear stage–storage relations (their Eqs. 8–13, with the
coefficient tables of their appendix) are exactly the area-weighted sum
of the two planar-triangle closures. The diagonal is chosen from the
elevation ordering of the four vertices, \f$n_1 \le n_2 \le n_3 \le n_4\f$,
so that the split follows the fold of the surface:

| Case | Topology | Diagonal | Sub-triangles |
|---|---|---|---|
| 1 | \f$n_1\f$ and \f$n_4\f$ diagonally opposite | \f$n_1\f$–\f$n_4\f$ | \f$(n_1, n_2, n_4)\f$ and \f$(n_1, n_3, n_4)\f$ |
| 2 | \f$n_1\f$ and \f$n_4\f$ adjacent, \f$n_2\f$ adjacent to \f$n_1\f$ | \f$n_2\f$–\f$n_4\f$ | \f$(n_1, n_2, n_4)\f$ and \f$(n_2, n_3, n_4)\f$ |
| 3 | \f$n_1\f$ and \f$n_4\f$ adjacent, \f$n_2\f$ adjacent to \f$n_4\f$ | \f$n_3\f$–\f$n_4\f$ | \f$(n_1, n_3, n_4)\f$ and \f$(n_2, n_3, n_4)\f$ |

*Table 9-3 Diagonal selection of the two-plane quadrilateral closure
(Begnudelli and Sanders, 2007, Cases 1–3)*

Ties in elevation keep cyclic order (a stable sort), and any consistent
choice is a valid split. With sub-triangle areas \f$A_1, A_2\f$ and each
sub-triangle's sorted elevations, the cell-mean depth at stage \f$\eta\f$ is

| | | | |
|---|---|---|---|
| \f[\bar{h}(\eta) = \frac{A_{1}\,\bar{h}_{1}(\eta) + A_{2}\,\bar{h}_{2}(\eta)}{A_{1} + A_{2}}\f] | | (9-34) | |

where \f$\bar{h}_{1}, \bar{h}_{2}\f$ are the regularized planar-triangle
relations of §9.4.1 — (9-6) above each sub-triangle's switch stage, the
tangent (9-22) below it, floored at zero — evaluated with the same
\f$\varepsilon\f$. Quads and triangles therefore share one regularization
and one round-trip contract, and the closed-form appendix coefficients
are an optimization the engine does not need. The slope of the sum,
which the Newton inverse uses, is

| | | | |
|---|---|---|---|
| \f[\frac{d\bar{h}}{d\eta} = \frac{A_{1}\,w_{1}^{*}(\eta) + A_{2}\,w_{2}^{*}(\eta)}{A_{1} + A_{2}}\f] | | (9-35) | |

with \f$w_{k}^{*}\f$ the wetted fraction (9-20) of sub-triangle \f$k\f$ above
its switch stage, \f$\varepsilon\f$ inside its linear tail, and zero once
that tail has reached zero depth.

The inverse \f$\eta(\bar{h})\f$ follows the same case ladder as §9.4.1,
with two differences in the fully wet and dry limits. Let \f$\bar{z}_w\f$ be
the area-weighted mean of the two sub-triangle mean beds — the true
mean bed of the two-plane surface — and \f$z_{top}\f$, \f$z_{low}\f$ the
highest and lowest of the six sorted elevations:

1. **Flat cell.** \f$z_{top} - z_{low} < 10^{-9}\f$ m: \f$\eta = \bar{z}_w + \max(\bar{h}, 0)\f$.
2. **Fully wet.** \f$\bar{h} \ge z_{top} - \bar{z}_w\f$: both sub-triangles
   are submerged and \f$\eta = \bar{z}_w + \bar{h}\f$ exactly.
3. **Dry.** \f$\bar{h} \le 0\f$: \f$\eta\f$ is the lower of the two
   sub-triangles' dry stages \f$\eta_s - \bar{h}_s/\varepsilon\f$ — the
   stage at which the regularized sum reaches zero.
4. **Otherwise** a safeguarded Newton iteration on the monotone sum
   (9-34) over the bracket \f$[\eta_{dry}, z_{top}]\f$, started from the
   flat guess \f$\bar{z}_w + \bar{h}\f$ (or the bracket midpoint if that
   lies outside it), with derivative (9-35); a step leaving the bracket
   is replaced by bisection, and iteration stops at
   \f$\lvert\Delta\eta\rvert < 10^{-13}(1 + R)\f$ with an 80-iteration cap.

The derivative the coupling needs, \f$d\eta/d\bar{h} = 1/\max(w^{*}, \varepsilon)\f$,
is bounded by \f$1/\varepsilon\f$ as on a triangle.

One consequence deserves stating. The `FLAT` closure (9-5) writes a quad's
bed as the vertex mean \f$z_c = \tfrac{1}{4}\sum z\f$, whereas the fully wet
branch of the two-plane relation uses \f$\bar{z}_w\f$, the mean bed of the
folded surface. The two coincide for a planar quad and differ otherwise,
so on a non-planar quad the two closures disagree even when the cell is
fully wet, by the difference of the two bed means — the flat closure is
exact for a fully wetted cell only when \f$z_c\f$ is the cell's true mean
bed, which for a quad the vertex mean is not. Wetting and drying
classification is unchanged: the `H_MOVE` hysteresis of §9.5.7 acts on
the cell-mean depth, and the paper's alternative vertex-wise criterion is
not adopted — its threshold needed per-roughness tuning in the authors'
own tests, and the flux-active set already plays that role.

Implementation: `src/engine/2d/mesh/QuadVfr.hpp` — `quadVfrPrecompute`
selects the diagonal once per quad and stores the six sorted elevations
and the two areas; `quadMeanDepthFromEta`, `quadWetFraction`,
`quadMeanDepthSlope`, `quadEtaFromMeanDepth` and `quadDEtaDMeanDepth`
are (9-34), (9-35) and the ladder above. The solver enters through
@ref openswmm::twoD::inertial::etaDepthQuadScalar and
@ref openswmm::twoD::inertial::volumeFromEtaQuadScalar in
`src/engine/2d/solver/InertialKernels.hpp`; the quad branch of
`cellEtaDepth` is kept out of line on purpose, because inlining its
Newton loop stopped the compiler inlining the triangle path that every
cell of every mesh runs. The `MeshBuilder` computes the per-quad data
(`quad_vfr_z`, `quad_vfr_a`) after the cell geometry.

<!-- source: src/engine/2d/mesh/QuadVfr.hpp:17-58,72-155,168-229; src/engine/2d/solver/InertialKernels.hpp:120-200; src/engine/2d/mesh/MeshBuilder.cpp:172-175; plans/2D_TRI_QUAD_MESH_PLAN_2026-09-06.md §2.2 -->

## 9.5 Numerical scheme

The discretization is a cell-centred finite-volume method with a
staggered face variable: cells hold volume, faces hold the unit-width
discharge \f$q\f$ normal to the face, positive from \f$L\f$ to \f$R\f$. Time
integration is explicit, with per-cell local time stepping.

### 9.5.1 The face momentum update

Each face integrates (9-2) along its own normal over its own step
\f$\Delta t_f\f$:

| | | | |
|---|---|---|---|
| \f[q^{n+1} = \frac{\hat{q} - g\,h_{f}\,\Delta t_{f}\,S}{1 + g\,\Delta t_{f}\,n_{f}^{2}\,\lvert\mathbf{q}_{f}\rvert / h_{f}^{7/3}}\f] | | (9-7) | |

with the free-surface slope

| | | | |
|---|---|---|---|
| \f[S = \frac{\eta_{R} - \eta_{L}}{d_{n}}\f] | | (9-8) | |

Three details in (9-7) carry weight.

**Friction is semi-implicit.** Writing the friction term with \f$q^{n+1}\f$
in the numerator and \f$\lvert\mathbf{q}\rvert\f$ from the previous state
puts it in the denominator, which is unconditionally stable: however
large the friction coefficient, the update can only shrink \f$q\f$ towards
zero, never overshoot through it. An explicit friction term would impose
a step limit that scales as \f$h^{7/3}/n^{2}\f$ — unusable on thin films,
which is where most of the cells are.

**The friction magnitude is taken from the flow vector rather than the
face-normal component.** Manning friction acting on the normal component is
\f$n^{2} q_{n} \lvert\mathbf{q}\rvert / h^{7/3}\f$. Using \f$\lvert q_n \rvert\f$ instead makes the damping a face applies depend on the face's
orientation relative to the flow — a face at 45° to a uniform sheet
under-damps by \f$\sqrt{2}\f$ — so no smooth surface can satisfy every face
of a triangulated slope simultaneously, and the steady state corrugates
cell to cell. The vector at the face is the mean of the two incident
cells' Perot-reconstructed discharge vectors (§9.5.4, Eq. 9-16), and
its magnitude is floored at the face's own discharge:

| | | | |
|---|---|---|---|
| \f[\lvert\mathbf{q}_{f}\rvert = \max\!\left( \lvert q_{f} \rvert,\ \left\lvert \tfrac{1}{2}(\mathbf{q}_{L} + \mathbf{q}_{R}) \right\rvert \right)\f] | | (9-24) | |

so a face whose cell reconstruction lags its own discharge — the first
firing after a front arrives, or immediately after activation — never
under-damps. With \f$\theta = 1\f$ the cell discharge vectors are not
allocated at all: the update uses \f$\hat{q} = q_f\f$ and
\f$\lvert\mathbf{q}_f\rvert = \lvert q_f \rvert\f$, recovering the original
Bates et al. (2010) scheme exactly. The friction exponent is evaluated
as \f$h^{7/3} = h^{2}\sqrt[3]{h}\f$ rather than through `pow()`.

**\f$\hat{q}\f$ is a lateral average, not \f$q\f$ itself.** With
`THETA` \f$= \theta\f$,

| | | | |
|---|---|---|---|
| \f[\hat{q} = \theta\,q_{f} + (1-\theta)\,\tfrac{1}{2}\left( \mathbf{q}_{L} + \mathbf{q}_{R} \right)\cdot\hat{\mathbf{n}}\f] | | (9-9) | |

\f$\theta = 1\f$ recovers the original Bates et al. (2010) scheme, which
carries no numerical diffusion and is prone to a checkerboard
oscillation in thin films on steep faces. \f$\theta < 1\f$ blends in the
neighbouring cells' reconstructed discharge and damps it — the weighted
formulation of de Almeida et al. (2012). The default \f$\theta = 0.8\f$
applies enough diffusion to suppress the oscillation without visibly
smearing fronts.

**Smoothing over a fixed time interval.** By default,
`THETA_REFERENCE_STEP = 0`: the authored weight is applied on every face
firing. Shortening a routing window can create more face firings per second
and increase this numerical damping. A positive `THETA_REFERENCE_STEP`
\f$T_\theta\f$, in seconds, instead defines the retention over that interval:

\f[
\theta_f = \exp\!\left(\frac{\Delta t_f}{T_\theta}\ln\theta\right),\qquad
\widehat q = q_f + (1-\theta_f)(q_{reconstructed}-q_f).
\f]

Here \f$\Delta t_f\f$ is the actual face step, including local-timestep tiers
and shortened window tails. For a fixed reconstructed target, subdividing
an interval gives the same total relaxation. The implementation evaluates
the blend fraction with `expm1` to retain precision at small steps; CPU and
Kokkos use the same scalar function. `THETA = 1` still disables blending
and retains the existing no-vector-friction branch described above.

For example, `THETA 0.8` with `THETA_REFERENCE_STEP 1` retains 80% of the
momentum difference over one second, independently of the number of face
steps. The equivalent relaxation timescale is
\f$-T_\theta/\ln\theta\f$. This is a numerical stabilization control, not a
discharge coefficient or a calibration to measured flow. Select the interval
explicitly and check timestep refinement, stability, heads and conservation.
Omitting it preserves the historical calculation and restart identity;
positive values are included in checkpoint compatibility checks. Surface
plugins must be rebuilt for GPU ABI v9, which includes the new option layout.

Finally the result is clamped:

| | | | |
|---|---|---|---|
| \f[\lvert q^{n+1} \rvert \le Fr_{max}\,h_{f}\sqrt{g\,h_{f}}\f] | | (9-10) | |

`FROUDE_MAX` defaults to 1.5. This is the steep-face guard: with no
convective term there is nothing in (9-2) to arrest acceleration down a
steep face, so the supercritical limit must be imposed rather than
resolved. Raising it lets genuinely transcritical cases run (§9.10) at
the cost of the guard.

As coded, one face firing over its step \f$\Delta t_f\f$ proceeds in a
fixed order: (i) evaluate the face depth (§9.5.2) and wall the face if
\f$h_f \le\f$ `DRY_DEPTH`, zeroing its momentum; (ii) form \f$\hat{q}\f$ by
(9-9) and the friction magnitude by (9-24); (iii) zero the free-surface
difference if it lies below the \f$10^{-12}\f$ m deadband (§9.5.3) and
form the slope (9-8); (iv) apply (9-7) and then the clamp (9-10);
(v) rescale by the positivity share (9-15) where it binds; (vi) book
\f$\pm\Delta M\f$ by (9-13). The stored face discharge is the post-clamp,
post-rescale value, so the momentum a face carries always matches the
mass it moved.

### 9.5.2 Face flow depth and wetting/drying

The depth in (9-7) is a property of the face, and how it is defined
decides when water is allowed to cross. This section applies to
`LOCAL_INERTIAL` and `DIFFUSIVE_WAVE`. `FULL_SWE` takes its face bed
from the two cells (§9.5.10) and does not read `FACE_RECONSTRUCTION`;
the note at the end of this section says what that means for a crest.
Under `FACE_RECONSTRUCTION MEAN` (the default):

| | | | |
|---|---|---|---|
| \f[h_{f} = \max(\eta_{L}, \eta_{R}) - \max(z_{c,L}, z_{c,R})\f] | | (9-11) | |

\f$h_f \le\f$ `DRY_DEPTH` makes the face a wall for that substep and its
momentum is zeroed. This is the standard "flow depth above the higher
bed" rule, and it is what makes the scheme handle wetting and drying
without regime-switching logic — but its bed is the higher *centroid*
elevation. A thin crest resolved as a line of high vertices — a levee, a
kerb, a road crown — has its height diluted by roughly a third when
averaged into the flanking centroids, so water crosses it before it
reaches it.

`FACE_RECONSTRUCTION VFR_FACE` uses instead the exact mean depth of the
driving surface over the wetted portion of the shared edge, evaluated
against the edge's **true endpoint elevations** \f$z_{lo} \le z_{hi}\f$
(Begnudelli and Sanders, 2007, Eq. 14):

| | | | |
|---|---|---|---|
| \f[h_{f} = 0\f] | \f$\eta \le z_{lo}\f$ | (9-12a) | |
| \f[h_{f} = \frac{(\eta - z_{lo})^{2}}{2(z_{hi}-z_{lo})}\f] | \f$z_{lo} < \eta \le z_{hi}\f$ | (9-12b) | |
| \f[h_{f} = \eta - \tfrac{1}{2}(z_{lo}+z_{hi})\f] | \f$\eta > z_{hi}\f$ | (9-12c) | |

with \f$\eta = \max(\eta_L, \eta_R)\f$. The quadratic branch matches value
and slope at both joins, so overtopping onset is \f$C^1\f$ and the flux does
not jump when the waterline crosses the edge. The gate (9-12a) is the
substantive part: a cell holding water pooled below the whole shared
edge conveys nothing across it. Embankments hold to their real crest,
and drainage no longer strands water on slopes.

Both branches are single-sourced and used identically by the interior
faces, the boundary edges and the GPU kernels, so all backends agree.

**Under `FULL_SWE` the option has no effect**, and the log says so when
`VFR_FACE` is set. The face bed there is the higher of the two cells'
equivalent beds (9-36), which lies below a crest drawn as a line of
high vertices. At `RECONSTRUCTION_ORDER 1` water crosses such a crest
before it reaches it. At `RECONSTRUCTION_ORDER 2` the face bed is the
bed of the edge itself (§9.5.10) and the crest holds, except next to a
cell that falls back to first order: a cell whose wet neighbors lie on
one line, such as a strip one cell wide, and a cell no deeper than
10 × `DRY_DEPTH`. To hold water at a crest under `FULL_SWE`, use
order 2 and keep more than one cell between the crest and the nearest
wall, or close the crest's edges with `[2D_EDGE_CONVEYANCE]`.

### 9.5.3 Well-balancedness

A body of water at rest over arbitrary bathymetry must stay at rest.
This is the C-property, and it is not automatic — a scheme that
discretizes the bed slope and the pressure gradient separately will
generally produce a spurious flux from their imbalance.

Writing the pressure gradient as the free-surface slope (9-8) makes the
property structural: at rest \f$\eta_L = \eta_R\f$, so \f$S = 0\f$ exactly, and
(9-7) with \f$\hat{q} = q = 0\f$ returns zero for any bed whatsoever.
Likewise a dry neighbour standing higher gives \f$h_f \le 0\f$ and the face
is a wall — there is no uphill creep to suppress.

One numerical guard is needed. The closure round-trip \f$V \to \eta\f$
introduces rounding noise of order 1 ulp, and the square-root character
of the friction balance amplifies it: a persistent \f$\Delta\eta \sim 10^{-16}\f$ m sustains \f$q \sim 10^{-6}\f$ m²/s. A slope below
\f$10^{-12}\f$ m is therefore set to exactly zero, far below any physical
head, after which the friction denominator decays \f$q\f$ geometrically and
rest states are exact rather than merely small. §9.10 measures the
result at \f$10^{-16}\f$ relative error on the SWASHES lake-at-rest cases.

**A body force must balance the same way.** A uniform wind stress
(§9.2.5) has a rest state too: a planar surface tilted so that
\f$g\,h\,\nabla\eta = \mathbf{k}\f$. The face law sees the surface only
through the chord slope (9-8), the head difference between the two
centroids divided by \f$d_n\f$. The obvious face source, the stress
component along the face normal \f$\mathbf{k}\cdot\hat{\mathbf{n}}\f$,
does not match that difference on a triangle whose centroid chord is not
parallel to its normal, so no planar surface can balance it on every face
of an unstructured mesh. In a closed rectangular basin it left a
cross-wind tilt of about 30 % of the setup and a standing circulation.
`LOCAL_INERTIAL` therefore projects the stress on the centroid chord, with
the same \f$d_n\f$ the slope uses:

| | | | |
|---|---|---|---|
| \f[F_{f} = r(h_{f})\,\frac{\bar{\mathbf{k}}_{f}\cdot(\mathbf{x}_{R} - \mathbf{x}_{L})}{d_{n}}, \qquad \bar{\mathbf{k}}_{f} = \tfrac{1}{2}(\mathbf{k}_{L} + \mathbf{k}_{R})\f] | Face wind source | (9-51) | |

entering (9-7) beside \f$-g\,h_f\,S\f$. For uniform \f$\mathbf{k}\f$ this
is the discrete difference of the potential \f$-\mathbf{k}\cdot\mathbf{x}\f$
over the same chord, so the surface
\f$\eta = \mathbf{k}\cdot\mathbf{x}/(g\,h_f)\f$ cancels it face by face on
any mesh, whatever the cells' shapes and the \f$d_n\f$ floor of (9-3). The
claim holds for `LOCAL_INERTIAL` only. `FULL_SWE` adds the stress as a
cell source beside a Godunov flux, and its first-order tilted rest state
carries a small steady current (§9.10.3).

### 9.5.4 The cell update, conservation and positivity

A face firing books the identical volume transfer into a per-side
accumulator:

| | | | |
|---|---|---|---|
| \f[\Delta M = q^{n+1}\,\xi\,\Delta t_{f}, \qquad \text{acc}_{L} \mathrel{-}= \Delta M, \quad \text{acc}_{R} \mathrel{+}= \Delta M\f] | | (9-13) | |

and a cell firing gathers and clears its own side of each incident
accumulator:

| | | | |
|---|---|---|---|
| \f[V^{n+1} = V^{n} + \sum_{f} \text{acc}_{f,i} + \Delta t_{c}\,A\,(i - e + s)\f] | | (9-14) | |

after which \f$\eta\f$ and \f$\bar{h}\f$ are recomputed through the closure of
§9.4. Because the two sides of a face are written from the *same*
floating-point product, conservation is exact by construction rather
than to within a tolerance — including across a local-time-stepping tier
interface, where the two sides apply their halves at different times
(§9.5.6). The sum of cell volumes plus pending accumulators is an
invariant of the face phase, and the engine can assert it directly
(`OPENSWMM_2D_MARCHER_CHECK`).

Positivity is enforced at face cadence rather than by a post-hoc clamp.
A cell has at most three outgoing faces, so capping each exporting face
at a share \f$\beta/3\f$ of its exporting cell's volume bounds the total
export at \f$\beta V\f$ per cell step without any cross-face coordination:

| | | | |
|---|---|---|---|
| \f[\lvert q^{n+1}\rvert\,\xi\,\Delta t_{f} \le \frac{\beta}{3}\,\frac{V_{exp}}{2^{\,k_{exp} - k_{f}}}\f] | | (9-15) | |

\f$\beta\f$ is `exchange_beta` (0.8). The tier ratio in the denominator
matters: an exporting cell republishes its volume only at its own
firings, and a finer face fires \f$2^{k_{exp}-k_f}\f$ times in between, so
without dividing the share the repeated takes drain the cell. When a
face is rescaled, the *same* rescaled flux updates both sides, so the
cap costs nothing in conservation. A zero floor at the cell update
remains as a backstop; with the face caps in place it does not engage.

The cell's discharge vector — needed for the friction magnitude and the
\f$\theta\f$ blend — is reconstructed at the cell's own cadence from its
face fluxes by the Perot (2000) formula:

| | | | |
|---|---|---|---|
| \f[\mathbf{q}_{i} = \frac{1}{A_{i}}\sum_{f} s_{f}\,q_{f}\,\xi_{f}\,\left( \mathbf{x}_{f} - \mathbf{x}_{i} \right)\f] | | (9-16) | |

with \f$s_f = \pm 1\f$ the outward orientation of face \f$f\f$ for cell \f$i\f$ and
\f$\mathbf{x}_f\f$ the edge midpoint.

### 9.5.5 The time step

Each cell's stable step follows from the gravity-wave celerity and its
own characteristic length:

| | | | |
|---|---|---|---|
| \f[\Delta t_{i} = \alpha \frac{L_{char,i}}{\sqrt{g h_{i}} + \lvert \mathbf{u}_{i}\rvert}\f] | | (9-17) | |

with \f$\alpha =\f$ `CFL_NUMBER`, default 0.7, and the base step of a macro
cycle \f$\Delta t_0 = \min_i \Delta t_i\f$, further capped by
`MAX_TIMESTEP`. Only active cells wetter than `DRY_DEPTH` enter the
census — a film the solver will not move imposes no constraint — and a
fully quiescent active set falls back to \f$\Delta t_0 =\f$ `MAX_TIMESTEP`.
The advective augmentation \f$\lvert\mathbf{u}_i\rvert = \lvert\mathbf{q}_i\rvert/h_i\f$ is evaluated from the Perot vector when
the depth exceeds \f$10^{-6}\f$ m and \f$\theta < 1\f$, and taken as zero
otherwise.

Under the local-inertial law the augmentation is limited to
\f$\lvert\mathbf{u}_i\rvert \le Fr_{max}\sqrt{g h_i}\f$, the clamp of (9-10) applied at
the cell depth, so \f$\Delta t_i \ge \alpha L_{char,i} / \left((1 + Fr_{max})\sqrt{g h_i}\right)\f$.
The limit is needed because \f$\mathbf{q}_i\f$ is built from face discharges that
are clamped at the *face* depth while it is divided by the *cell mean*
depth. A cell that holds a film while deeper neighbors feed it — an inlet
cell draining to the 1D network, or a partly wet cell on a steep bank —
then reports a quotient of hundreds to thousands of m/s that no water
travels at, and without the limit that one cell collapses
\f$\Delta t_0\f$ for the whole mesh. `FULL_SWE` and `DIFFUSIVE_WAVE` do not
apply the limit.

\f$L_{char}\f$ is the operator-derived length of (9-4) rather than a
geometric proxy, and the difference matters. The face update couples cells through \f$g h \xi_f/(A\,d_{n,f})\f$;
the worst (odd–even) mode of that operator has eigenvalue \f$\lambda = 2(gh/A)\sum_f \xi_f/d_{n,f}\f$, and the explicit update is linearly stable
for \f$\Delta t \le 2/\sqrt{\lambda}\f$, which is exactly (9-4) divided by
the celerity. Defining \f$L_{char}\f$ this way makes \f$\alpha\f$ a **true
Courant fraction**: \f$\alpha = 1\f$ is the linear stability limit on any
mesh, and the default 0.7 is a uniform 30 % margin. A raster of squares
recovers the classical \f$c\,\Delta t/\Delta x \le 1/\sqrt{2}\f$; a
union-jack pair of right triangles gets \f$0.408\,\Delta x\f$. The obvious
geometric proxy \f$2A/\xi_{max}\f$ returns \f$0.707\,\Delta x\f$ on that same
union-jack mesh — an overstatement by \f$\sqrt{3}\f$, and the reason
frictionless basins seiched at nominal Courant numbers that looked
conservative.

Between full rebuilds the tier lists are frozen while depths keep
evolving, so \f$\Delta t_0\f$ is re-minimized every macro cycle. It may be
**tightened** at any time — every tier still satisfies \f$\Delta t_i \ge 2^{k}\Delta t_0\f$ — but growing it requires reassigning tiers and
therefore waits for a rebuild.

### 9.5.6 Local time stepping

A flood mesh is heterogeneous by nature: a 0.5 m cell at a coupled
manhole and a 20 m cell on a floodplain differ by two orders of
magnitude in stable step. Marching the whole mesh at the smallest one
wastes almost all of the work.

The solver instead assigns each cell a power-of-two tier \f$k\f$ from the
ratio \f$\Delta t_i/\Delta t_0\f$, capped at `LTS_TIERS` (default 4,
allowing an 8× spread; up to 8 tiers, 128×). A macro cycle is
\f$2^{K-1}\f$ base substeps; tier \f$k\f$ fires every \f$2^{k}\f$ substeps with
\f$\Delta t = 2^{k}\Delta t_0\f$. Within a substep all due faces fire first,
then all due cells — faces read the surfaces their incident cells
published at those cells' last firings.

**A face belongs to the finer of its two incident cells' tiers.** It
therefore always integrates at the rate the sharper side needs, reading
the coarser side's surface frozen since that cell last fired. This is
what makes tier interfaces safe without interpolation, and (9-13) is
what makes them conservative: the same \f$\pm\Delta M\f$ is booked once and
applied by each side at its own firing.

Cells whose forcing changes at the fastest cadence are pinned to tier 0
regardless of their Courant number — boundary cells and cells carrying a
1D coupling point. For these cells the forcing, rather than the
celerity, sets the resolution requirement.

The per-cell step that feeds the tier assignment is closure-specific:
(9-17) under the local-inertial law, the Courant bound (9-41) on the
isoperimetric length under `FULL_SWE`, and the diffusion bound (9-43)
under `DIFFUSIVE_WAVE`. Each is capped by `MAX_TIMESTEP`, and the tiers
are built from whichever applies.

**Global-step mode.** `RECONSTRUCTION_ORDER 2` under `FULL_SWE`
(§9.5.10) with the two-stage SSP-RK2 scheme (`ORDER2_TIME_SCHEME
RK2`) integrates over the global active lists: `LTS_TIERS` is
reduced to 1 with a notice and every active cell and face fires each
substep at \f$\Delta t_0\f$. The default MUSCL-Hancock scheme is one
stage and keeps the tiers on every marcher: a cell's half-step
increments are fitted once per its own interval, over its own step,
and a face beside a coarser cell scales that side's increment to the
face's time lag (a side of the face's own tier reads the factor 1
exactly, so one tier reproduces the global-step results bit for bit);
the cells of a tier refit their gradients at the start of each of
their intervals, and a frozen coarser neighbor keeps those of its own
start. `LTS_TIERS 1` selects the
global-step mode by hand for any closure; it is bit-identical to the
tiered path on a mesh where tiering finds nothing to separate.

**Front-cadence tiers.** Under `FRONT_REBUILD` (§9.5.7) the dry cells of
the widened halo would otherwise be assigned the coarsest tier — a dry
cell's (9-17) is unbounded — so a front could enter them only every
\f$2^{K-1}\f$ substeps regardless of how wide the halo is. After the tier
assignment, every dry active cell is therefore pulled down to the finest
tier among its active neighbours, and the pull is propagated across the
halo rings by a Gauss–Seidel sweep over the faces (at most five passes,
stopping early when nothing changes). The sweep is kept serial on
purpose: a Jacobi form reaches a different fixed point inside the ring
budget, and on the Bellinge 30-minute slice that difference changed the
`DIFFUSIVE_WAVE` inflow and spill volumes materially for a 4 % saving on
the `FULL_SWE` deck alone. The receiving cells then update at the
front's own cadence.

<!-- source: src/engine/2d/solver/ExplicitInertialSolver.cpp:59-63,102-107,700-722,748-783,1859-1909; docs/manuals/reference/hydraulics/sections/Chapter9-TwoDimensional.md:579-604 (retained text) -->

### 9.5.7 The active set

Most of a rain-on-grid mesh is not flowing. A cell is **flux-active**
only above `H_MOVE` (default 3 mm), with hysteresis: entering cells need
\f$h_{move} + \delta\f$, active cells stay until \f$h_{move} - \delta\f$, where
\f$\delta = \min(1\ \text{mm},\ h_{move}/2)\f$. Scaling the band with
`H_MOVE` matters on shallow benchmarks — a fixed ±1 mm band made
`H_MOVE` \f$= 10^{-4}\f$ require 1.1 mm to activate, ten times the requested
threshold, which freezes wetting fronts in place.

Two rules complete the set. **A face flows only when both incident cells
are active** — a one-sided face would export volume into a cell whose
update never runs, and measured as an 18 % basin loss when it was
allowed. A **one-ring halo** around the active set therefore guarantees
an advancing front always has an active receiving cell.

Inactive cells are not skipped, they are integrated **lazily**: rainfall
and held coupling accumulate as pure storage over the whole interval
since the last synchronization, in one pass, because a cell below
`H_MOVE` has no face flux by construction. This is what makes
rain-on-grid over a large dry mesh nearly free. A rainfall rate as such
never activates a cell — activation follows only from the accumulated
depth crossing the threshold at a rebuild, which is the point of the
lazy tier — whereas a nonzero coupling flux activates its cell
immediately, as do the pinned boundary and coupling-point cells of
§9.5.6.

The active set and the tier assignment are rebuilt every four macro
cycles rather than every substep; the cost of the rebuild is \f$O(n_{cells})\f$
and dominated everything else when it ran per routing step on a large
mesh.

**Front-triggered rebuilds (`FRONT_REBUILD`).** Between rebuilds the
active set is frozen, so a wetting front can cross at most one cell ring
per rebuild period. Under the local-inertial law that is not a practical
restriction (§9.5.9): a fast front implies a small \f$\Delta t_0\f$, so the
four-cycle period shrinks with the front's own time scale. A Godunov
front under `FULL_SWE` is different — it travels at about \f$2\sqrt{gh}\f$,
one cell per base substep at Courant ½, and crosses the one-ring halo
inside a single macro cycle, after which it stalls until the next
rebuild. That stall is what pinned the Ritter and Thacker results before
the option existed. `FRONT_REBUILD` replaces the fixed cadence with a
breach trigger. The halo is widened to five rings (`kFrontHaloRings`,
enough for such a front to cross a macro cycle of \f$2^{K-1}\f$ substeps),
its outer ring — an active cell with an inactive neighbour — is marked
as the *frontier*, and a cell firing that finds a frontier cell at or
above the activation depth \f$h_{on}\f$ of the last rebuild raises a breach
flag; the next macro cycle then rebuilds immediately instead of waiting
out the cadence. The dry cells of the widened halo are pulled to the
front's tier cadence (§9.5.6), since a wide halo of cells that fire only
at the coarsest tier would stall the front just as surely.

`AUTO` (the default) switches the trigger on under `FULL_SWE` only. It
stays off under `LOCAL_INERTIAL`, which keeps that closure bit-identical
to its earlier results, and off under `DIFFUSIVE_WAVE`, whose
\f$\Delta x^{2}\f$-bounded step moves a front a fraction of a cell per macro
cycle so the cheap cadence suffices. `YES` and `NO` force it either way
for any closure.

<!-- figure spec: plan view of a wetting front on a dry mesh: the flux-active cells, the one-ring halo of the default cadence, the five-ring halo and marked frontier ring under FRONT_REBUILD, and the breach cell whose depth crossing h_on triggers the early rebuild -->
![Figure 9-3](figures/png/hydraulics_ch9_active_set.png)

*Figure 9-3 The flux-active set at a wetting front: the default one-ring halo, the front-rebuild halo and the breach that forces an early rebuild*

<!-- source: src/engine/2d/solver/ExplicitInertialSolver.cpp:59-63,126-134,595-603,627-676,759-783,1443-1446; src/engine/2d/data/SolverOptions2D.hpp:214-221; src/engine/2d/input/SectionHandlers2D.cpp:195-199; docs/manuals/reference/hydraulics/sections/Chapter9-TwoDimensional.md:606-636 (retained text) -->

### 9.5.8 Data layout and the substep algorithm

The solver's working set is three structure-of-arrays blocks, sized
once at initialization.

**Per unique interior face** (built by the edge enumeration of §9.3):
the incident cells \f$c_L < c_R\f$; the edge length \f$\xi\f$; the unit normal
\f$\hat{\mathbf{n}}\f$ oriented \f$L \to R\f$ and the edge midpoint; the
reciprocal face-normal centroid separation \f$1/d_n\f$ of (9-3); the
squared face roughness \f$n_f^2 = \left(\tfrac{1}{2}(n_L + n_R)\right)^2\f$; the sorted true endpoint bed elevations \f$z_{lo} \le z_{hi}\f$ of the shared edge (for `VFR_FACE`); and the two flat
edge-slot indices \f$3t + e\f$ used to publish fluxes back into the
per-cell edge arrays. The prognostic state per face is the discharge
\f$q\f$ and the two pending-transfer accumulators \f$\text{acc}_L\f$,
\f$\text{acc}_R\f$ of (9-13), plus a face tier.

**Per cell**: the conserved volume \f$V\f$ and the reconstructed \f$\eta\f$ and
\f$\bar{h}\f$; the source rates (rainfall, evaporation demand, coupling
flux, all m/s); the Perot discharge vector \f$(q_{cx}, q_{cy})\f$,
allocated only when \f$\theta < 1\f$; the characteristic length \f$L_{char}\f$
of (9-4); the tier, the active flag and the tier-0 pin flag; and a CSR
incidence — for cell \f$i\f$ the incident unique faces with orientation
signs \f$\pm 1\f$ — so the continuity gather is a race-free per-cell loop.

**CPU transport and reconstruction storage.** Private species face accumulators
use `[face * species_count + species]`; cell gathering handles up to eight
species in one incidence walk without changing each species' edge-summation
order. Public cell-mass storage is unchanged. At second order, the existing
`gex_`/`gey_` vectors contain elevation gradients in their first cell-count
block and depth gradients in their second block, alongside the four velocity
gradient vectors and RK stage buffers. This adds two cell-count arrays of
doubles to gradient storage relative to elevation/velocity-only reconstruction.
The complete CPU strategy is documented in @ref engine_manual_2d_cpu.

**Per vertex**: coordinates and bed elevation, plus the reconstruction
stencils of §9.9. Per flat edge slot: the published volumetric flux
and the boundary-condition tables of §9.6.

One solver advance over a window \f$[t,\ t + \Delta t]\f$ executes:

1. Reset the per-advance ledgers: boundary accumulators, coupling
   accumulators \f$\int Q\,dt\f$, and the per-node spill budget.
2. Loop until the window is filled:
   1. Every fourth macro cycle, **rebuild**: settle all pending face
      accumulators into their cells; integrate lazy sources on
      inactive cells over the interval since the last synchronization;
      reseed the active set with the hysteretic threshold of §9.5.7
      plus the pinned cells; grow the one-ring halo; recompute the CFL
      census and \f$\Delta t_0\f$; assign cell tiers
      \f$k = \min\!\left(K - 1, \lfloor \log_2(\Delta t_i/\Delta t_0) \rfloor\right)\f$ with pinned and coupled cells forced to \f$k = 0\f$;
      set each face's tier to the finer of its cells and zero the
      momentum of any face with an inactive side. Between rebuilds,
      only re-minimize \f$\Delta t_0\f$ from the live depths — tightening
      is always safe, growing waits for the rebuild.
   2. If the active set is empty, stride to the end of the window; the
      lazy tier keeps accumulating.
   3. Set \f$\Delta t_0 \leftarrow \min(\Delta t_0, \text{remaining})\f$.
      If a full macro cycle of \f$2^{K-1}\f$ base substeps would overshoot
      the window, settle the accumulators, collapse every active cell
      to tier 0, and finish the window with single global substeps
      (the *tail*); a rebuild is forced afterwards.
   4. Run the macro cycle: for each base substep \f$s\f$, fire the faces
      of every due tier (\f$s \bmod 2^k = 0\f$) with \f$\Delta t_f = 2^k\Delta t_0\f$ in the order of §9.5.1, then fire the due cells
      with \f$\Delta t_c = 2^k \Delta t_0\f$ — each cell gathers and
      clears its own side of every incident accumulator, applies its
      sources, floors the volume at zero, reruns the closure of §9.4
      and refreshes its Perot vector (9-16). Tier-0 cell firings
      additionally integrate the boundary edges of §9.6 and the live
      junction exchange of §9.7.
3. Land any remaining lazy sources at the window end.
4. Publish the flux picture: interior faces re-limit \f$q\f$ against the
   published surfaces (the update's own clamp used the depths it saw;
   the subsequent cell pass moved them) and write \f$\pm q\,\xi\f$ into
   both edge slots; boundary slots carry the window-mean applied flux
   so the router's booking recovers the exact applied volume.

The face and cell passes are OpenMP-parallel with static scheduling
and the project's `THREADS` setting. Each face is written by exactly
one iteration and touches only its own accumulator slots, and each
cell gathers only its own accumulator sides, so both passes are
race-free and bit-identical to serial execution for any thread count.
The boundary and coupling loops are serial; they are perimeter- and
point-count-sized. The quantity \f$\sum_i V_i + \sum_f (\text{acc}_{L,f} + \text{acc}_{R,f})\f$ is invariant under the face phase and is asserted
directly when `OPENSWMM_2D_MARCHER_CHECK` is set.

Figure 9-4 assembles the co-advance batch of §9.7.3 and the marcher's
substep loop into one workflow.

<!-- workflow: coupling_batch -->
<pre class="mermaid">
flowchart TD
    A[1D routing step completes - node heads current] --> B{Pending span reaches the sync batch}
    B -- no --> A
    B -- yes --> C[Save surface diagnostic state]
    C --> D[Outfall transfers and ledgers already applied each routing step]
    D --> E[Refresh rainfall, forcing overrides and boundary values]
    E --> F[Marcher advance over the batch span]
    F --> G{Rebuild due}
    G -- yes --> H[Settle accumulators, lazy sources, active set, tiers, dt0]
    G -- no --> I[Tighten dt0 from live depths]
    H --> J[Macro cycle of base substeps]
    I --> J
    J --> K[Fire due faces - depth, blend, update, clamp, positivity, book dM]
    K --> L[Fire due cells - gather, sources, closure, Perot]
    L --> M[Tier-0 firings - boundary edges and live junction exchange]
    M --> N{Batch span filled}
    N -- no --> G
    N -- yes --> O[Book junction and boundary ledgers; outfalls already booked]
    O --> P[Queue exchange volumes for uniform delivery to 1D lateral inflow]
    P --> Q[Clear one-shot forcings, reset window accumulators]
    Q --> A
</pre>

*Figure 9-4 One 1D–2D co-advance batch and the explicit marcher's
substep loop within it (rendered diagram)*

Implementation:
@ref openswmm::twoD::ExplicitInertialSolver::advance drives the loop;
`openswmm::twoD::ExplicitInertialSolver::fireFaces`,
`openswmm::twoD::ExplicitInertialSolver::fireCells`,
`openswmm::twoD::ExplicitInertialSolver::syncAndRebuild`,
`openswmm::twoD::ExplicitInertialSolver::settleAccumulators` and
`openswmm::twoD::ExplicitInertialSolver::refreshDt0` implement the
numbered steps. The face layout and CSR incidence are built by
@ref openswmm::twoD::InertialEdges::build
(`src/engine/2d/solver/InertialEdges.cpp`); the scalar kernels live in
`src/engine/2d/solver/InertialKernels.hpp`; the cell state arrays are
@ref openswmm::twoD::SurfaceStateData
(`src/engine/2d/data/SurfaceStateData.hpp`).

### 9.5.9 Wetting and drying: the complete rule set

The scheme has no regime-switching logic; wetting and drying emerge
from a small set of thresholds applied uniformly. Table 9-1 collects
them.

| Constant | Value | Origin | Role |
|---|---|---|---|
| `DRY_DEPTH` | 0.001 m | `[2D_OPTIONS]` | Face-wall depth, friction depth floor, evaporation taper scale, coupling ramp scale, CFL census cutoff |
| `H_MOVE` | 0.003 m | `[2D_OPTIONS]` | Flux-activation depth |
| \f$\delta\f$ | \f$\min(0.001\ \text{m},\ h_{move}/2)\f$ | derived | Activation hysteresis half-band |
| \f$\varepsilon\f$ | 0.01 | `VFR_MIN_WET_FRAC` | Wetted-fraction floor of the VFR closure |
| slope deadband | \f$10^{-12}\f$ m | fixed | Free-surface differences treated as exactly zero |
| flat-relief guard | \f$10^{-9}\f$ m | fixed | Cell or edge relief below which the geometry is flat |
| \f$\beta\f$ | 0.8 | fixed | Positivity and exchange availability fraction |
| rebuild cadence | 4 macro cycles | fixed | Active-set and tier refresh period |

*Table 9-1 Wetting and drying thresholds and guards of the 2D solver
(SI units)*

**The face-wet criterion.** A face conveys only when its flow depth
exceeds `DRY_DEPTH`: under `MEAN` the depth (9-11), under `VFR_FACE`
the wetted-edge depth (9-12) of the driving surface over the edge's
true endpoint beds. A face that fails the test is a wall for that
substep and its momentum is set to exactly zero — walls carry no stale
discharge into their next wet substep. A face also requires both
incident cells active (§9.5.7); faces bordering an inactive cell have
their momentum zeroed at the rebuild.

**How a dry cell wets.** The activation thresholds carry hysteresis,

| | | | |
|---|---|---|---|
| \f[h_{on} = h_{move} + \delta, \qquad h_{off} = \max(0,\ h_{move} - \delta), \qquad \delta = \min(0.001,\ h_{move}/2)\f] | | (9-25) | |

entering cells needing \f$h_{on}\f$ and active cells persisting to
\f$h_{off}\f$. A dry cell gains water in one of three ways. Distributed
sources (rainfall) accumulate lazily as pure storage; the cell joins
the active set at the first rebuild whose census finds its depth at or
above \f$h_{on}\f$. A concentrated source — a nonzero coupling flux —
activates the cell at the next rebuild regardless of depth, as does
membership in the pinned set. A neighbouring active cell activates it
through the one-ring halo, after which the shared face joins the face
lists; the first term to act on the newly wet cell is then the mass
transfer (9-13), driven by the slope term of (9-7) integrated from
\f$q = 0\f$ — the friction denominator is near unity at \f$q = 0\f$, so the
initial specific discharge after one face step is \f$-g\,h_f\,\Delta t_f\,S\f$.

**How a front advances.** Between rebuilds the active set is frozen,
so a wetting front can cross at most one cell ring per rebuild period
(four macro cycles). This is not a practical restriction: a fast front
implies a small \f$\Delta t_0\f$ through (9-17), so the rebuild period
shrinks with the front's own time scale, and the halo guarantees the
front always finds an active receiving cell — a one-sided face is
never allowed to fire (§9.5.7).

**Shorelines and the lake at rest.** A dry neighbour standing higher
gives \f$h_f \le 0\f$ under (9-11) and the face is a wall — there is no
uphill creep to suppress. Under the VFR closure the partially wet
shoreline cell's \f$\eta\f$ is exact rather than biased high (§9.4), and
under `VFR_FACE` the gate (9-12a) blocks conveyance across any edge
whose low point stands above the driving surface, so an emerged bump
holds a lake at rest exactly. The \f$10^{-12}\f$ m slope deadband removes
the closure round-trip noise that would otherwise sustain a
\f$\sim 10^{-6}\f$ m²/s residual discharge (§9.5.3); the emerged-bump
verification case of §9.10 measures the combined result at
\f$1.4 \times 10^{-16}\f$ relative depth error.

**Draining and positivity.** Every exporting face is capped at the
tier-scaled \f$\beta/3\f$ share of its exporting cell's volume, Eq.
(9-15), so a cell's at most three outgoing faces can remove at most
\f$\beta V\f$ per cell step with no cross-face coordination. Boundary
edges and the coupling exchange clamp in volume space — the applied
change is recomputed after flooring the provisional volume at zero, so
booking matches application exactly. The cell update keeps a plain
zero floor as a backstop; with the caps in place it does not engage
(a debug build with `OPENSWMM_2D_MARCHER_CHECK` reports any clamp
below \f$-10^{-12}\f$ m³).

**The friction depth floor.** No separate floor exists: the face-wall
test guarantees \f$h_f >\f$ `DRY_DEPTH` \f$= 1\f$ mm before (9-7) is
evaluated, so \f$h_f^{7/3} \ge 10^{-7}\f$ m\f$^{7/3}\f$ and the semi-implicit
denominator is always finite. Because friction enters only through the
denominator, it can shrink \f$q\f$ toward zero and never reverse it.

**Rain and evaporation on dry cells.** The evaporation sink is the
demand rate tapered by a cubic Hermite ramp below `DRY_DEPTH`,

| | | | |
|---|---|---|---|
| \f[e_{eff} = e \cdot \sigma\!\left( h/h_{dry} \right), \qquad \sigma(t) = \min(1, t)^{2}\left( 3 - 2\min(1, t) \right)\f] | | (9-26) | |

with \f$e_{eff} = 0\f$ for \f$h \le 0\f$ or \f$e \le 0\f$ — a drying cell cannot
evaporate more water than it holds, and negative demand is treated as
zero rather than as a condensation source. Rainfall on an inactive
cell integrates in a single lazy pass over the whole interval since
the last synchronization; the result is floored at zero volume, so a
forced evaporation override on a dry cell is harmless.

Figure 9-5 sketches the geometry the rules act on: the three wetting
cases of the planar-bed cell (§9.4.1) and the wetted-edge face gate
(§9.5.2).

![Figure 9-5](figures/png/hydraulics_ch9_vfr_wetting_cases.png)

*Figure 9-5 Wetting cases of a planar-bed triangular cell and the
wetted-edge face gate*

Implementation: the face-wet tests are
@ref openswmm::twoD::inertial::faceFlowDepth and
@ref openswmm::twoD::inertial::faceFlowDepthVfr over
@ref openswmm::twoD::inertial::faceDepthFromEta; the positivity share
is applied in `openswmm::twoD::ExplicitInertialSolver::fireFaces`
with the scale factor of
@ref openswmm::twoD::inertial::positivityScale; the hysteretic
activation, halo and lazy source passes are
`openswmm::twoD::ExplicitInertialSolver::syncAndRebuild` and
`openswmm::twoD::ExplicitInertialSolver::lazySourcesOnly`; the
evaporation taper is @ref openswmm::twoD::evapSink
(`src/engine/2d/solver/SurfaceFluxCalculator.hpp`). The slope deadband
is `kEtaDeadband` in `src/engine/2d/solver/InertialKernels.hpp`.

### 9.5.10 The full shallow-water face flux

Under `MOMENTUM_EQUATION FULL_SWE` a face firing evaluates one Godunov
flux from the two adjacent cell states — free surface \f$\eta\f$, mean depth
\f$\bar{h}\f$ and cell momentum \f$\mathbf{q} = (hu, hv)\f$ — and books mass and
momentum on both sides from the same products. The steps, in the order
coded:

**Hydrostatic reconstruction.** Each side's bed is taken consistent with
its storage, \f$z_L = \eta_L - \bar{h}_L\f$ and \f$z_R = \eta_R - \bar{h}_R\f$ —
the cell mean bed under `FLAT`, the flat-equivalent bed under `VFR`,
which is what keeps a uniform \f$\eta\f$ an exact rest state under either
closure — and both depths are reconstructed against the higher of the
two (Audusse et al., 2004), after the side on the lower bed has been
raised where the surface falls with the bed (Xia et al., 2017):

| | | | |
|---|---|---|---|
| \f[z_{f} = \max(z_{L}, z_{R}), \qquad h_{L}^{*} = \max(0,\ \eta_{L} + d_{L} - z_{f}), \qquad h_{R}^{*} = \max(0,\ \eta_{R} + d_{R} - z_{f})\f] | | (9-36) | |
| \f[d_{L} = \min(z_{R} - z_{L},\ \eta_{R} - \eta_{L})\ \ \text{if}\ z_{L} < z_{R}\ \text{and}\ \eta_{L} < \eta_{R}, \qquad d_{R} = \min(z_{L} - z_{R},\ \eta_{L} - \eta_{R})\ \ \text{if}\ z_{R} < z_{L}\ \text{and}\ \eta_{R} < \eta_{L}\f] | else zero | (9-36a) | |

Without the raise, a sheet thinner than the bed step between two cells
meets the face as a fall onto a dry bed: the lower side reconstructs to
zero depth and the flux becomes \f$h(u + 2\sqrt{gh})/3\f$, which holds
neither the slope nor the roughness (Delestre et al., 2012). With it,
a uniform sheet has the same depth on both sides of every face and
flows at the rate its momentum balance gives. A level surface is not
raised, and a surface that falls less than the bed is raised only to
level, so the lake at rest is unchanged.

A side whose cell depth is at or below `DRY_DEPTH`, or whose
reconstructed depth vanishes, carries zero velocity, which removes the
\f$q/h\f$ blow-up at fronts; the reconstruction alone already removes the
"dry cell standing higher" flux. A face dry on both sides carries
nothing and books nothing. The velocities are rotated into the face
frame, \f$u_n = \mathbf{u}\cdot\hat{\mathbf{n}}\f$ and
\f$u_t = \mathbf{u}\cdot\hat{\mathbf{t}}\f$ with \f$\hat{\mathbf{t}} = (-n_y, n_x)\f$.

**Wave speeds.** With \f$c = \sqrt{g h^{*}}\f$ on each side, the
two-rarefaction estimate (Toro, 2001, §10.4) for a wet–wet face and the
exact dry-bed front speeds otherwise:

| | | | |
|---|---|---|---|
| \f[u^{\star} = \tfrac{1}{2}(u_{L} + u_{R}) + c_{L} - c_{R}, \qquad c^{\star} = \tfrac{1}{2}(c_{L} + c_{R}) + \tfrac{1}{4}(u_{L} - u_{R})\f] | wet–wet | (9-37a) | |
| \f[S_{L} = \min(u_{L} - c_{L},\ u^{\star} - c^{\star}), \qquad S_{R} = \max(u_{R} + c_{R},\ u^{\star} + c^{\star})\f] | wet–wet | (9-37b) | |
| \f[S_{L} = u_{L} - c_{L}, \qquad S_{R} = u_{L} + 2c_{L}\f] | dry right | (9-37c) | |
| \f[S_{L} = u_{R} - 2c_{R}, \qquad S_{R} = u_{R} + c_{R}\f] | dry left | (9-37d) | |

**The HLLC flux.** On the state \f$\mathbf{U} = [h,\ h u_n,\ h u_t]\f$ with
physical flux \f$\mathbf{F} = [h u_n,\ h u_n^{2} + \tfrac{1}{2} g h^{2},\ h u_n u_t]\f$,

| | | | |
|---|---|---|---|
| \f[\mathbf{F}_{f} = \mathbf{F}_{L}\ \ (S_{L} \ge 0); \qquad \mathbf{F}_{f} = \mathbf{F}_{R}\ \ (S_{R} \le 0); \qquad \text{else}\ \ F_{h,n} = \frac{S_{R}F_{L} - S_{L}F_{R} + S_{L}S_{R}(U_{R} - U_{L})}{S_{R} - S_{L}}\f] | mass and normal momentum | (9-38a) | |
| \f[F_{t} = F_{h}\,u_{t}^{up}, \qquad S^{\star} = \frac{S_{L}\,d_{R} - S_{R}\,d_{L}}{d_{R} - d_{L}}, \quad d = h^{*}(u_{n} - S)\f] | tangential momentum | (9-38b) | |

The HLL middle state serves mass and normal momentum; the tangential
momentum is a passive scalar upwinded on the contact speed \f$S^{\star}\f$
(Toro, 2001, Eq. 10.70), which falls back to the mean normal velocity
when both sides are at rest. Species ride the mass flux from the side
\f$S^{\star}\f$ points away from. The momentum flux is rotated back to
\f$(x, y)\f$.

**The bed-slope correction.** Each side receives, per unit face length,

| | | | |
|---|---|---|---|
| \f[\mathbf{c}_{L} = \left[ \tfrac{1}{2}\,g\left( h_{L}^{*2} - \bar{h}_{L}^{2} \right) + \tfrac{1}{2}\,g\,h_{L}^{*}\,(d_{R} - d_{L}) \right]\hat{\mathbf{n}}, \qquad \mathbf{c}_{R} = -\left[ \tfrac{1}{2}\,g\left( h_{R}^{*2} - \bar{h}_{R}^{2} \right) - \tfrac{1}{2}\,g\,h_{R}^{*}\,(d_{R} - d_{L}) \right]\hat{\mathbf{n}}\f] | | (9-39) | |

The second term is half the weight of the side's face depth over the
raise of (9-36a), directed toward the lower bed. The two sides together
carry the centered bed-slope force
\f$\tfrac{1}{2}\,g\,(h_{L}^{*} + h_{R}^{*})\,d\f$; a cell in a uniform
sheet of depth \f$h\f$ over a bed step \f$\Delta z\f$ receives
\f$g\,h\,\Delta z\f$ from its two faces, and a cell beside a dry higher
cell receives the pressure of a wall. At rest the HLLC flux is \f$[0,\ \tfrac{1}{2} g h^{*2},\ 0]\f$ and (9-39)
cancels it face by face, so a lake at rest over any bed is an exact
steady state — the C-property of §9.5.3 in conservative form. Walls
close the same balance: every `WALL` boundary slot of a wet cell
contributes a mirror-state Riemann flux (same depth, reversed normal
velocity) that carries no mass but \f$\tfrac{1}{2} g h^{2}\f$ of normal
momentum, booked at the cell's own cadence from a per-cell list of wall
slots; without it a cell at rest beside a wall would accelerate away
from it. An open boundary edge adds its share to the same balance (§9.6).

**The mass flux where friction is stiff.** The mass flux of (9-38a)
carries a wave term of the order of \f$\sqrt{g h}\,\Delta\eta\f$ that
knows nothing of bed friction; friction acts on the cell momentum
afterwards, in (9-40). Where friction takes the momentum in less time
than a wave needs to cross a cell, as in a thin sheet over a rough bed,
that term moved water at the speed of a frictionless wave, and only a
mesh much finer than the patch brought the depth back. There the
momentum equation is the balance
\f$g\,h\,\nabla\eta = -\kappa\,\mathbf{q}\f$, with
\f$\kappa = g\,n^{2}\,\lvert\mathbf{q}\rvert / h^{7/3}\f$ the rate at
which (9-40) takes a cell's momentum. The face therefore carries

| | | | |
|---|---|---|---|
| \f[\tilde{F}_{h} = \alpha\,F_{h} + (1 - \alpha)\,q_{\kappa}, \qquad \alpha = \frac{1}{1 + \theta^{4}}, \qquad \theta = \frac{\kappa_{f}\,\Delta x_{f}}{2\sqrt{g\,h_{f}}}, \qquad q_{\kappa} = -\frac{g\,h_{f}}{\kappa_{f}}\,\frac{\eta_{R} - \eta_{L}}{\Delta x_{f}} - \sigma_{f}\,q_{t}\f] | | (9-39a) | |
| \f[F_{h}^{\,f} = \max\bigl(-\lvert F_{h}\rvert,\ \min(\tilde{F}_{h},\ \lvert F_{h}\rvert)\bigr)\f] | | (9-39b) | |

with \f$\kappa_f = (h_L\kappa_L + h_R\kappa_R)/(h_L + h_R)\f$ the
depth-weighted mean of the two cells' rates, \f$h_f\f$ the higher of the
two surfaces over the higher of the two cell beds, \f$\Delta x_f\f$ the
distance between the two cell centers along the face normal,
\f$\sigma_f\f$ the along-face distance between the two centers divided
by \f$\Delta x_f\f$, and
\f$q_t = (h_L\kappa_L\,q_{t,L} + h_R\kappa_R\,q_{t,R})/(h_L\kappa_L + h_R\kappa_R)\f$
the two cells' momentum along \f$\hat{\mathbf{t}}\f$, weighted as
\f$\kappa_f\f$ is.

\f$q_\kappa\f$ is the discharge of that balance. It is linear in the surface
slope, and its rate comes from the cells' own momentum, so it does not
depend on how the mesh is turned against the flow: in a uniform sheet
\f$\kappa = g\,n\sqrt{S}/h^{2/3}\f$ and \f$(g h/\kappa)\,S\f$ is the
Manning discharge of (9-42), whose normal part each face then carries.
A flux that applied Manning's square root to the slope along the face
normal alone carries up to 1.44 times that discharge on triangles. The
term in \f$\sigma_f\f$ removes the along-face part of the two-center
surface difference where the line between the centers is not normal to
the face, which in the same balance is \f$-\kappa_f\,q_t/(g h_f)\f$ per
metre; it vanishes on squares and equilateral triangles. The weights
matter beside a rough patch: the smooth cell's fast flow along the patch
edge needs next to no surface slope, and has next to no weight. With the
plain mean of the two cells that flow crossed the face, and on squares
split into triangles the first column of a patch of \f$n = 10\f$ held
9 mm where it holds 30 mm on the squares.

\f$\theta\f$ is the friction rate times the time a wave needs to cross
half the spacing. The wave term of the Riemann flux is \f$\theta\f$
times the first term of \f$q_\kappa\f$, so \f$\theta\f$ is the factor by
which the Riemann flux overshoots what friction allows, and (9-39a) is
that term times \f$(\theta + \theta^{4})/(1 + \theta^{4})\f$ there: the
Riemann flux to fourth order where friction is slow
(\f$\theta \ll 1\f$: deep water, smooth beds), the friction-limited
discharge where it is stiff, and never more than 1.09 times the latter
between. Still water and a frictionless bed have \f$\kappa_f = 0\f$ and
keep the Riemann flux exactly. The depth weights give a nearly dry cell
at a wetting front almost no say, so the front over a dry bed keeps its
Riemann flux.

(9-39b) limits the result to the size of the Riemann flux. Friction only
takes momentum, so a face cannot pass more water with it than the
frictionless flux of the same two states. \f$q_\kappa\f$ takes its rate
from the momentum the cells have now, and while they are still picking
up speed that rate is low and \f$q_\kappa\f$ too high: without the limit
a 1 cm film above a 0.5 m drop emptied in half the time the Riemann flux
takes, which already passes the most a free overfall can. Where the
limit holds, the flux is the Riemann flux and the scheme is the one of
(9-38a); a sheet that runs at its Manning speed has
\f$F_h = q_\kappa\f$ and is not limited.

Only the mass flux is changed: the momentum fluxes keep their Riemann
values and (9-40) still acts on each cell. A face the Riemann solver
closed stays closed, species ride the flux of (9-39b), and the step
bound of (9-41) stands as it is, since no face carries more than its
Riemann flux. Every solver carries the same flux (CPU, Kokkos, Metal,
WebGPU).

**Booking.** The per-edge conveyance factor \f$\psi\f$ of §9.3 is the
open share of the edge. The mass flux is \f$\psi F_h^{\,f}\f$. Each side's
momentum is \f$\psi\f$ times its open-face momentum, \f$\mp\mathbf{F} +
\mathbf{c}\f$, plus \f$1-\psi\f$ times the mirror-state wall flux of its
own state, the same flux a `WALL` slot gives. Scaling the flux vector
alone, as the scheme did before, left the pressure of the closed share
unanswered: a pool at rest behind a factor of 0.5 reached more than
1 m/s, and a factor of 0 was not a wall. The positivity share of (9-15), with \f$\beta/n_v\f$ per face,
scales mass and momentum together so the two stay consistent; under
this closure it is a backstop rather than the guarantee (below). The
stored face discharge is the limited mass flux, \f$\pm\Delta M\f$ is booked
into the volume accumulators exactly as in (9-13), and the momentum
accumulators receive \f$(-\mathbf{F} + \mathbf{c}_{L})\,\xi\,\Delta t_f\f$ on
the exporter side and \f$(+\mathbf{F} + \mathbf{c}_{R})\,\xi\,\Delta t_f\f$
on the receiver side.

**The cell update.** A cell firing gathers its volume by (9-14) and its
momentum by

| | | | |
|---|---|---|---|
| \f[\mathbf{q}^{\,n+1} = \mathbf{q}^{*}\ \Big/\ \tfrac{1}{2}\left( 1 + \sqrt{1 + 4a\,\lvert\mathbf{q}^{*}\rvert} \right), \qquad \mathbf{q}^{*} = \frac{A\,\mathbf{q}^{\,n} + \sum_{f}\text{macc}_{f,i}}{A}, \qquad a = \frac{g\,\Delta t_{c}\,n^{2}}{h_{new}^{7/3}}\f] | | (9-40) | |

— the gathered momentum, then implicit Manning friction against the
**new** depth, which can only shrink \f$\lvert\mathbf{q}\rvert\f$. The
divisor is the closed-form solution of
\f$q + a\,q\lvert q\rvert = q^{*}\f$ for the discharge after the step
(Xia and Liang, 2018), so a steady flow on a slope is Manning's flow at
any step length. With the discharge before the step in the friction
term, \f$q^{*}/(1 + a\lvert q^{*}\rvert)\f$, strong friction left a flow
of \f$h^{7/3}/(g\,\Delta t\,n^{2})\f$ whatever the slope. Sources
(rain, coupling, infiltration, evaporation) move volume only, so the
velocity adjusts with the depth; a cell that fell to `DRY_DEPTH` or below
carries no momentum. The cell momentum stands in for the Perot vector
(9-16) of the default closure wherever the marcher needs a cell velocity.

**The step bound.** First-order Godunov with hydrostatic reconstruction
is positivity-preserving at a Courant number of one half on triangles
and quadrilaterals, and the bound is enforced rather than assumed:

| | | | |
|---|---|---|---|
| \f[\Delta t_{i} = \alpha\,\frac{2A_{i}/P_{i}}{\sqrt{g h_{i}} + \lvert\mathbf{u}_{i}\rvert}, \qquad \alpha \le \tfrac{1}{2}\f] | | (9-41) | |

with \f$P_i\f$ the cell perimeter. `CFL_NUMBER` above ½ is reduced to ½ with
a notice. The isoperimetric length replaces \f$L_{char}\f$ of (9-4) because
the positivity argument is about the volume a cell's faces can remove in
one step, not about the odd–even mode of the staggered operator.

**Second order (`RECONSTRUCTION_ORDER 2`).** The CPU route reconstructs
the free-surface elevation, and the velocity where the wet stencil
permits it. The depth follows the limited surface: its gradient is the
limited surface gradient less the cell's bed slope \f$\nabla z_i\f$, the
Green–Gauss slope from the cell's vertex elevations. On a triangle that
is the plane through its three vertices; on a quadrilateral it is the
mean slope of its bilinear bed. The bed used by this flux is the
cell-equivalent bed \f$z_i=\eta_i-h_i\f$. With VFR storage this is an
algebraic equivalent of the stored mean depth, not a replacement for the
geometric bed used by the volume–stage closure. At face midpoint
\f$\mathbf{x}_f\f$, with \f$\mathbf{r}_{if}=\mathbf{x}_f-\mathbf{x}_i\f$,

\f[
\eta_{if}=\eta_i+\nabla\eta_i^{\ell}\cdot\mathbf{r}_{if},\qquad
h_{if}=h_i+(\nabla\eta_i^{\ell}-\nabla z_i)\cdot\mathbf{r}_{if},\qquad
z_{if}=\eta_{if}-h_{if}=z_i+\nabla z_i\cdot\mathbf{r}_{if}.
\f]

The superscript \f$\ell\f$ denotes the limited gradient. Reconstructing
only elevation over a constant cell bed gives the wrong face-depth
variation on a slope. Fitting and limiting the depth on its own, as the
scheme did until #388, clipped its gradient at a smooth depth
maximum, such as the middle of a sloshing basin, and gave each side of a
face a different bed. Taking the depth from the limited surface and the
bed slope gives, in a wet triangle, a face bed equal to the mean of the
face's two vertex elevations, the same from both sides. A flat surface
stays flat at every face whatever the bed, so the lake at rest holds.

**Connected wet stencil.** A neighbour contributes only when it is
active, its depth exceeds `DRY_DEPTH`, and both cell surfaces stand more
than `DRY_DEPTH` above the equivalent-bed sill
\f$\max(z_i,z_j)\f$. A wet cell behind a dry sill is not a sample of the
same connected water surface. Boundary faces have no neighbour in the
interior-face incidence list. Cells with
\f$h_i\le10\,\texttt{DRY_DEPTH}\f$ retain zero gradients. Under
`HANCOCK` a cell left with no gradient at all takes no half-step
increment: its predictor would hold friction alone, without the slope
force that such a cell receives at its faces (9-39), and would slow a
sheet thinner than the bed step to its neighbors.

The surface and the velocity components are fitted by
inverse-distance-squared weighted least squares to the connected wet
neighbors. In a wet interior all three are fitted. A rejected dry,
inactive or sill-blocked neighbor makes the cell a shoreline cell, which
fits only \f$\eta\f$. For centroid offsets \f$\mathbf{d}_{ij}\f$,

\f[
M=\sum_j\frac{\mathbf{d}_{ij}\mathbf{d}_{ij}^{T}}
                         {\lVert\mathbf{d}_{ij}\rVert^2},\qquad
\mathbf{b}_w=\sum_j\frac{\mathbf{d}_{ij}(w_j-w_i)}
                         {\lVert\mathbf{d}_{ij}\rVert^2},\qquad
\nabla w=M^{-1}\mathbf{b}_w.
\f]

At least two connected neighbours are required, with
\f$\det M>0.01(\operatorname{tr}M)^2\f$. This scale-independent test
rejects nearly collinear stencils (a spectral condition number of about
98 is the upper limit). An insufficient or rejected stencil stays first
order. The shoreline velocity gradients remain zero even when the
surface/depth fit succeeds. Extrapolating velocity from the remaining
wet cells can export water faster than momentum and accelerate the
residual film; keeping the exporting cell's velocity avoids that failure
observed in the distorted-mesh review.

**Limiting and face-depth positivity.** Barth–Jespersen factors constrain
the surface and the velocity components using connected wet neighbours and their face midpoints,
and the midpoints of the cell's wall faces, where the reflecting wall
flux reads the reconstructed state; all are bounded by the same
neighbor extrema. Without the wall faces, a lake at rest on a walled
strip, where every cell touches a wall, left rest from rounding level
and reached 0.2 m within 200 s. The depth is not limited on its own. A
further check at every cell covers every face midpoint, including faces
omitted from the wet fit, since thin water over a steep bed would
otherwise reconstruct a negative depth at its downhill faces. For the
depth increment \f$\delta h_{if}\f$,

\f[
\theta_i=\min\left(1,\min_{\delta h_{if}<-h_i}
                    \frac{-h_i}{\delta h_{if}}\right),\qquad
(\nabla h_i^{\ell},\nabla\eta_i^{\ell})\leftarrow
\theta_i(\nabla h_i^{\ell},\nabla\eta_i^{\ell}).
\f]

An empty inner minimum imposes no additional reduction. Scaling both
gradients together keeps a flat surface flat, so the lake at rest holds;
the face bed then lies the fraction \f$\theta_i\f$ of the way from
\f$z_i\f$ to the cell's plane. This is a slope restriction before the Riemann solve; simply
clipping an extrapolated negative depth would define a different
polynomial. The hydrostatic cut and available-volume flux bound remain
separate safeguards.

![Figure 9-6](figures/png/hydraulics_ch9_reconstruction.png)

*Figure 9-6 Coupled surface/depth reconstruction and the connected-wet-stencil decision at a shoreline. The drawing is schematic, not model output.*

**Pressure and bed-force consistency.** Hydrostatic cutting uses
\f$z_f^*=\max(z_{Lf},z_{Rf})\f$ and
\f$h_i^*=\max(0,\eta_{if}-z_f^*)\f$. The scalar correction for side
\f$i\f$, before multiplication by its outward normal, is

\f[
C_i=\frac{g}{2}\left[(h_i^*)^2-h_{if}^2
                     -(h_i+h_{if})(z_{if}-z_i)\right].
\f]

The last term integrates the bed force with the mean cell/face depth
along the centroid-to-face segment. It vanishes on a flat bed. At
constant elevation, \f$z_{if}-z_i=h_i-h_{if}\f$, so the expression reduces
to \f$g[(h_i^*)^2-h_i^2]/2\f$, the first-order hydrostatic correction.
Thus a reconstructed cell can meet a first-order cell without losing
the lake-at-rest cancellation. The common Riemann mass flux is still
booked once with opposite signs; these side-specific pressure terms
supply the bed force in momentum, not an additional water transfer.

**Two stages and their ledgers.** With volume and momentum state
\f$\mathbf U\f$, SSP-RK2 (Heun) advances
\f$\mathbf U^1=\mathbf U^0+\Delta t L(\mathbf U^0)\f$,
\f$\mathbf U^2=\mathbf U^1+\Delta t L(\mathbf U^1)\f$, then
\f$\mathbf U^{n+1}=(\mathbf U^0+\mathbf U^2)/2\f$ over the global
active lists. Both stages recompute gradients and fluxes. Volume–stage
closure is refreshed after the averaged state is formed. Source and
exchange ledgers must receive the same trapezoidal weighting as the
state: boundary/coupling volumes, infiltration and node spill budgets
must not count two complete time intervals. Friction is applied through
the cell momentum update. A coupled 2D aquifer publishes its
infiltration offer afresh at each stage, which keeps the coupling
second order (the one-stage schemes take the held `INFIL_STEP` rate),
and an aquifer-covered cell below `H_MOVE` stays source-only: its
sources and cell update run every stage, its faces do not flow.

Requested RK2 second order reduces `LTS_TIERS` to 1 with a notice
(HANCOCK keeps the tiers on every marcher, §9.5.6). Active
surface transport keeps second order: each of the two stages carries the
rows on its own first-order upwind mass fluxes, and the stage results are
averaged with the water, so the rows are second order in time and upwind
in space (concentrations are not reconstructed). Request order 1
explicitly when transport should retain multiple tiers. Standalone CPU passive pollutant/age CLOSED_FORM/ENSLAVED/SIGMA groundwater supports
the shared RK2 transaction, authored wells and HEAD/FLOW edges. Groundwater
reactions/heat and network/catchment/runtime owners remain guarded; see
Hydrology §9.11 and the groundwater transport design for the exact profile.

Implementation: `src/engine/2d/solver/SweKernels.hpp` — `faceFlux`
(first order), `faceFluxReconBed` (second order; `faceFluxRecon` retains the constant-bed compatibility entry point), `hllcFlux`, `waveSpeeds`,
`bjLimiter`, `frictionUpdate`; the face firing is
`openswmm::twoD::ExplicitInertialSolver::fireFacesSwe`, the momentum
gather and wall booking are the `FULL_SWE` branch of `fireCells`, the
gradients are `computeLimitedGradientsSwe` and the two-stage step is
`runRk2Step` in `src/engine/2d/solver/ExplicitInertialSolver.cpp`; the
perimeter length is `cell_lpos` in `InertialEdges`.

<!-- source: src/engine/2d/solver/SweKernels.hpp:17-47,75-115,119-159,171-229,231-288,290-309; src/engine/2d/solver/ExplicitInertialSolver.cpp:82-121,1005-1111,1453-1497,1790-1909; src/engine/2d/solver/InertialEdges.cpp:141-147; src/engine/2d/solver/InertialKernels.hpp:312-316 -->

### 9.5.11 The diffusive-wave face law and its \f$\Delta x^{2}\f$ bound

Under `MOMENTUM_EQUATION DIFFUSIVE_WAVE` a face firing evaluates the
face depth exactly as the default closure does — (9-11) under `MEAN`,
(9-12) under `VFR_FACE`, a wall at or below `DRY_DEPTH` with the
discharge zeroed — applies the \f$10^{-12}\f$ m deadband of §9.5.3 to the
free-surface difference, and then replaces (9-7) with the quasi-steady
Manning balance,

| | | | |
|---|---|---|---|
| \f[q_{f} = -\,\frac{h_{f}^{5/3}\,S}{n_{f}\,\sqrt{\max(\lvert S \rvert,\ S_{\varepsilon})}}, \qquad S = \frac{\eta_{R} - \eta_{L}}{d_{n}}, \qquad S_{\varepsilon} = \frac{\text{FLUX\_DH\_EPS}}{d_{n}}\f] | | (9-42) | |

with \f$n_f = \tfrac{1}{2}(n_L + n_R)\f$ the face roughness. The floor
\f$S_{\varepsilon}\f$ is what makes an explicit diffusive wave usable:
without it the conductance \f$h^{5/3}/(n\sqrt{\lvert S\rvert})\f$ diverges
as the surface flattens, and the flux across a nearly level pond grows
without bound. Below the floor the discharge is linear in \f$S\f$, which
keeps the C-property — the flux still vanishes with the slope — while
bounding the transmissivity. `FLUX_DH_EPS` is a head difference (default
4 mm), so the floor scales with the face spacing. The conveyance factor,
the positivity share \f$\beta/n_v\f$ of (9-15) and the booking (9-13) are
those of the default closure, and the face discharge is recomputed from
scratch at every firing — nothing is remembered from the previous one.

Substituting (9-42) into (9-1) makes the scheme a nonlinear diffusion
\f$\partial h/\partial t = \nabla\cdot(K\nabla\eta)\f$, \f$K = h^{5/3}/(n\sqrt{\lvert S\rvert})\f$,
and the explicit step of such an equation is bounded by
\f$\Delta t \le L^{2}/(4K)\f$. Per cell,

| | | | |
|---|---|---|---|
| \f[\Delta t_{i} = \alpha\,\min\!\left( \frac{L_{char,i}^{2}\,n_{i}\,\sqrt{S_{max,i}}}{4\,h_{i}^{5/3}},\ \frac{\sqrt{2}\,\beta}{4}\,\frac{L_{char,i}\,n_{i}}{h_{i}^{2/3}\,\sqrt{S_{max,i}}} \right), \qquad S_{max,i} = \max\!\left( \max_{f}\lvert S_{f}\rvert,\ \frac{\text{FLUX\_DH\_EPS}}{L_{char,i}} \right)\f] | | (9-43) | |

with \f$\alpha =\f$ `CFL_NUMBER` reused as the safety fraction,
\f$L_{char}\f$ the operator length of (9-4), and \f$S_{max}\f$ the largest
free-surface slope over the cell's faces at the rebuild (walled faces
count as zero); a dry cell is unbounded, and `MAX_TIMESTEP` caps the
result. The second term is the outflow bound. The positivity share of
(9-15) lets a face take \f$\beta/n_v\f$ of its exporting cell's water in
one firing (\f$\beta =\f$ `EXCHANGE_BETA`), and a face of a square or of an
equilateral triangle running at Manning's velocity
\f$v = h^{2/3}\sqrt{S}/n\f$ takes that share in
\f$(\sqrt{2}\,\beta/4)\,L_{char}/v\f$. On a thin sheet on a steep slope
this is shorter than the diffusion bound. Engines before 6.0.0-alpha.4
applied the diffusion bound alone; a longer step then had the share clip
the flow, and a thin sheet ran slower than Manning's law by an amount
set by the step. With both bounds a sheet on square cells aligned with
the slope runs at Manning's rate whatever the step. On cells turned
against the slope, or on triangles, it still runs too fast in this
release, because the face law takes the square root of the face-normal
slope where Manning's law needs the full slope magnitude: 1.19 times
Manning's discharge on squares at 45° to the slope, 1.06 to 1.46 times on
split triangles, with part of the flow carried sideways. `LOCAL_INERTIAL`
shares the triangle error through its two-point face slope; `FULL_SWE`
is not affected. The slope census is refreshed at every rebuild and every
\f$\Delta t_0\f$ re-minimization. Because the bound scales as \f$L^{2}\f$
while (9-17) scales as \f$L\f$, a fine cell at a coupling point is
punished far more severely under this closure, and the tier spread of
§9.5.6 is what keeps the rest of the mesh from paying for it. No Froude
clamp and no \f$\theta\f$ blend are applied — there is no inertia to damp.

Boundary edges under this closure use the collapsed-Manning conductance
of §9.6 for every type, and `FRONT_REBUILD` stays off by default because
a diffusive front cannot outrun the fixed rebuild cadence (§9.5.7).

Implementation: `src/engine/2d/solver/DiffusiveKernels.hpp` —
`faceDischarge` is (9-42) and `cellDiffusiveDt` is (9-43); the face
firing is `openswmm::twoD::ExplicitInertialSolver::fireFacesDiffusive`
and the slope census `refreshDiffusiveSlopes` in
`src/engine/2d/solver/ExplicitInertialSolver.cpp`.

<!-- source: src/engine/2d/solver/DiffusiveKernels.hpp:17-39,60-81; src/engine/2d/solver/ExplicitInertialSolver.cpp:123-124,684,716-720,845,865-867,890-909,1113-1160,1523-1527 -->

## 9.6 Boundary conditions

Boundary edges — those claimed by only one cell — default to no-flux
walls. `[2D_BOUNDARY_CONDITIONS]` assigns any of five types per edge:

```
[2D_BOUNDARY_CONDITIONS]
;;TRI  EDGE  TYPE  [PARAM_1  [PARAM_2  [GROUP]]]
```

| Type | Parameter | Meaning |
|---|---|---|
| `WALL` | — | Zero flux (default) |
| `NORMAL_FLOW` | signed bed slope \f$S\f$ | Manning flow \f$q = \mathrm{sign}(S)\,h^{5/3}\sqrt{\lvert S\rvert}/n\f$ per metre of edge; a positive slope falls away from the domain and drains it, a negative one feeds it with the interior depth (it cannot wet a dry cell) |
| `SPECIFIED_STAGE` / `TS_STAGE` | head, or time series | Prescribed free-surface elevation |
| `SPECIFIED_FLOW` / `TS_FLOW` | discharge per metre, or time series | Prescribed unit discharge, outward positive |
| `RATING_CURVE` | curve name | Stage → unit discharge lookup, resolved each step from the boundary cell's stage |

`TRI` is the cell index of §9.3.1 and `EDGE` the local edge — 0..2 for a
triangle, 0..3 for a quad. `PARAM_2` is reserved and is written as `*`;
it must be present whenever `GROUP` is. **`GROUP`** is an optional
label, the sixth token of the row (`*` for none). It is stored with the
row and written back by the `.inp` writer unchanged, and the engine
never acts on it: it exists so that the edges of one shoreline, tidal
reach or outfall line can be addressed together by a user interface or
a script — assigned, re-typed or deleted as a set — without the engine
having an opinion about which edges belong together. A row that writes a
group also writes its `*` placeholder, so the two are never confused.

Time series and curve names are resolved to registry indices once, on
the first advance, and evaluated every routing step thereafter.
Prescribed stages share the mesh's vertical datum and prescribed flows
the project's flow units, so both are converted to SI on the same terms
as the mesh itself (§9.7.4). Under `FACE_RECONSTRUCTION VFR_FACE` every
type conveys with the wetted-edge depth (9-12) of the driving surface
over the boundary edge's own endpoint beds, so a cell whose water pools
away from an outlet edge does not leak through it. This holds for
`LOCAL_INERTIAL` and `DIFFUSIVE_WAVE`; `FULL_SWE` does not read the
option (§9.5.2).

How a boundary edge is integrated depends on the momentum closure.

**Local inertial.** A stage boundary is integrated with the interior
momentum law, not with a conductance. The ghost state holds
\f$\eta = \eta_{bc}\f$ with a zero-gradient discharge, sitting across the edge
at the centroid-to-edge distance \f$d_e\f$ of (9-33) — \f$2A/(3L)\f$ for a
triangle — and (9-7) is applied to it exactly as to an interior face,
followed by the Froude clamp (9-10). The earlier treatment — a collapsed
Manning flux toward the prescribed stage — was a diffusive-wave law
grafted onto an inertial interior, and it showed: its conductance
saturated the equilibrium clamp into a Dirichlet cell, and every
boundary-driven steady case floated one head jump, of order
\f$v^{2}/2g\f$, above the stage it had been given. The bump cases of §9.10
pass because of this change. A per-substep equilibrium clamp remains as
a backstop: one substep may move a cell at most to the prescribed stage,
never past it. At the inertial law's gravity-scale fluxes it rarely
binds; on a tiny cell it prevents overshoot. The other three types apply
their per-metre discharge directly — the Manning law above for
`NORMAL_FLOW`, the prescribed value for `SPECIFIED_FLOW` and
`RATING_CURVE` — and the edge's contribution is added to the cell's
Perot vector (9-16), without which a cell fed through its boundary
carried a systematic \f$(1-\theta)\f$ drag on every face.

**Full shallow water.** Every boundary edge is a ghost-cell Riemann
problem: the ghost state per type is chosen in the outward-normal frame
and (9-36)–(9-39) are evaluated against it, giving both a mass flux and
a momentum change for the cell.

An open edge is treated as one more side of its cell. It is evaluated at
the state the cell's step began with, the state the interior faces and
walls used, and its momentum joins the sum of (9-40) before friction
acts. The hydrostatic pressures of all sides then cancel around a cell at
rest, so still water stays still against a stage held at its own level,
a zero prescribed flow or a zero-slope normal-flow edge, on a straight
or a stepped boundary and on any bed. Up to 6.0.0-alpha.3 the open edges
were evaluated after the cell had taken the momentum of its other sides
and its friction. That order drove a spurious current along an open edge
(about 1 m/s on a stepped one in 1.2 m of still water) and added an error
in proportion to the step to every open-boundary flow.

- `WALL` mirrors the normal velocity; the mass flux is zero and the
  pressure balance is closed (§9.5.10).
- `NORMAL_FLOW` prescribes the Manning mass flux above, with the ghost
  velocity \f$q/h_i\f$; a zero slope, depth or roughness conveys nothing and
  the ghost is a mirror — a bare zero-gradient ghost is an absorbing
  boundary and drained a lake at rest through an inert outlet.
- `SPECIFIED_STAGE` holds \f$\eta_{bc}\f$. For subcritical flow one
  characteristic leaves the domain, so its Riemann invariant fixes the
  ghost velocity for the prescribed depth,

| | | | |
|---|---|---|---|
| \f[u_{n,g} = u_{n} + 2\left( \sqrt{g h_{i}} - \sqrt{g h_{g}} \right), \qquad h_{g} = \max(0,\ \eta_{bc} - z_{i})\f] | | (9-44) | |

  rather than a bare copy of the interior velocity; under supercritical
  outflow (\f$u_n \ge \sqrt{g h_i}\f$) no characteristic enters and the
  ghost is transmissive — the prescribed stage cannot act. Inflow is
  held to at most critical at the prescribed depth,
  \f$u_{n,g} \ge -\sqrt{g h_{g}}\f$: a stage is one quantity and cannot
  supply a supercritical stream, and under supercritical inflow no
  characteristic leaves, so (9-44) would copy the interior's inflow
  speed back and let the stream feed itself.
- `SPECIFIED_FLOW` and `RATING_CURVE` are flux boundaries: the mass flux
  is the prescribed value verbatim, because the Riemann solve's own
  mass flux is a wave-speed-weighted blend of the interior and
  prescribed states that under-delivered the SWASHES bump inflows by
  7–21 % and reversed a supercritical inlet outright. The ghost still
  sets the momentum flux and keeps the Audusse pressure balance, so its
  depth is the physical boundary depth: the critical depth
  \f$(q^{2}/g)^{1/3}\f$ on a dry cell (dry-bed inflow), the interior depth
  for outflow or supercritical inflow, and for subcritical inflow the
  depth that the outgoing invariant \f$r = u_n + 2\sqrt{g h_i}\f$ and the
  discharge together fix,

| | | | |
|---|---|---|---|
| \f[2\sqrt{g}\,s^{3} - r\,s^{2} + q = 0, \qquad s = \sqrt{h_{g}}\f] | | (9-45) | |

  solved by a safeguarded Newton iteration from the interior depth and
  falling back to it when no physical root converges — a fallback costs
  accuracy in the momentum flux, never conservation.

No equilibrium clamp is applied under this closure — the Riemann flux is
bounded by the two states — and when the availability clamp below
shrinks the requested mass, the edge's momentum is rescaled in the same
ratio.

**Diffusive wave.** Every type is served by the collapsed-Manning
conductance the local-inertial stage boundary retired: for
`SPECIFIED_STAGE` the per-metre flux toward the prescribed stage is
\f$-\,h_{up}^{5/3}\,\mathrm{sign}(\Delta\eta)\,\rho(\lvert\Delta\eta\rvert)/(n\sqrt{d_e})\f$
with \f$h_{up}\f$ the upwind depth and \f$\rho\f$ the regularized square root
of (9-27) with `FLUX_DH_EPS` in place of \f$\varepsilon_o\f$ — the same
\f$C^{1}\f$ quadratic below the floor, the bare root above it — so the
transmissivity stays bounded as the two surfaces level; the other three
types apply their per-metre discharge as above. Under the default
closure `FLUX_DH_EPS` is not consulted at all: the inertial stage law
replaced the only place it acted.

Whatever the closure, exchange is clamped in **volume** space and the
booked flux re-derived from the applied change, so what is reported is
exactly what was applied: the provisional volume is floored at zero, and
under the local-inertial and diffusive laws a stage boundary is also
held at the prescribed stage by the equilibrium clamp. Cumulative
boundary volume is tracked per edge, outward positive, and enters the
2D mass balance of §9.9.

<!-- source: plans/2D_INPUT_FORMAT_SPEC.md:210-235; src/engine/2d/input/SectionHandlers2D.cpp:862-916; src/engine/core/InpWriter.cpp:1025-1045; src/engine/2d/data/BoundaryData.hpp:44-55; src/engine/2d/solver/SurfaceFluxCalculator.cpp:70-83,92-176; src/engine/2d/solver/ExplicitInertialSolver.cpp:1505-1660,1911-2069; src/engine/2d/solver/SweKernels.hpp:313-349; docs/manuals/reference/hydraulics/sections/Chapter9-TwoDimensional.md:880-919 (retained text) -->

### 9.6.1 Selective tangential wall friction

`WALL` remains impermeable and free-slip. Select a solid exterior edge with
`WALL_DRAG Cw` in `[2D_BOUNDARY_CONDITIONS]` to add tangential traction:

```ini
[2D_BOUNDARY_CONDITIONS]
;; TRI EDGE TYPE       PARAM_1 PARAM_2 GROUP
12     1    WALL_DRAG  0.01    *       THROAT
```

The example coefficient is a diagnostic value, not a material recommendation.
The convention is `tau_t/rho = -Cw |u_t| u_t` (no factor of one half; Darcy
friction factor `f` corresponds to `Cw=f/8`). `Cw` must be finite and
nonnegative; zero is free-slip. It is independent of bed Manning roughness.
The finite-volume force uses edge length times wetted wall height; VFR
integrates the edge endpoint elevations against the current water surface.
Only wall-parallel momentum is changed. Exact scalar drag decay, composed
symmetrically over wall faces, removes kinetic energy without reversing the
wall-parallel component in a single wall update. Normal impermeability and
resolved pressure/form drag are retained. Do not also assign a duplicate
empirical contraction/form-loss term for the same resolved geometry.

Initial support: CPU `MOMENTUM_EQUATION FULL_SWE`, `LTS_TIERS 1`, orders 1/2,
uncoupled surface hydraulics. Smagorinsky may be on or off. Its interior stress
has zero exterior traction; `WALL_DRAG` supplies the selected wall traction
once. Unsupported closures, coupling and wall checkpoint profiles are refused.
Wall coefficients can be authored through `swmm_2d_get_edge_wall_drag` and
`swmm_2d_set_edge_wall_drag` (OPENED/BUILDING only), and Python
`Surface2D.get_edge_wall_drag` / `set_edge_wall_drag`. INP, mesh sidecars and
GeoPackage preserve the prescription. Runtime wall edits are unsupported.

The run log reports selected face count and cumulative wall energy removal
divided by density, in m5/s2. A constant prescribed Cw is a partial-slip drag
closure; it is not a smooth/rough log-law wall function or a resolved no-slip
boundary layer. Mesh, timestep and coefficient sensitivity remain necessary.

For authoring APIs, first call `swmm_2d_prepare_for_edit` (Python
`Surface2D.prepare_for_edit()`) after opening the model. Positive wall drag
and nonempty groups are checked against authored edge connectivity, before
runtime neighbours have been built. Triangle INP/sidecar/GeoPackage wall
round trips are qualified. For quad wall edge 3, use INP: the existing
GeoPackage boundary table restricts local edge indices to 0–2.

## 9.7 Coupling to the one-dimensional network

Coupling is bidirectional and mass-conservative, and it is where a 2D
module earns or loses its credibility. Two mechanisms exist, one for
junctions and one for outfalls.

### 9.7.1 Junction exchange

`[2D_VERTEX_NODE_MAP]` and `[2D_TRIANGLE_NODE_MAP]` associate a mesh
vertex or cell with a SWMM node, with a discharge coefficient \f$C_d\f$
(default 0.65) and an exchange area. With the legacy
`COUPLING_LAW ORIFICE`, exchange is an orifice law on the head difference:

| | | | |
|---|---|---|---|
| \f[Q = C_{d}\,A_{eff}\,\mathrm{sign}(\Delta h)\,\sqrt{2g}\ \varphi\!\left(\lvert\Delta h\rvert\right), \qquad \Delta h = h_{2D} - h_{1D}\f] | | (9-18) | |

positive draining the surface into the network. Three regularizations
turn (9-18) from a stiffness source into something an explicit solver
can integrate:

**A bounded square root.** \f$dQ/d\Delta h \to \infty\f$ as \f$\Delta h \to 0\f$
is exactly the regime a fill-and-spill manhole hovers in. Below 2 cm,
\f$\varphi\f$ is a \f$C^1\f$ quadratic matching \f$\sqrt{x}\f$ in value and slope at
the join and having finite slope at zero.

**A capped-pipe gate.** A manhole with its lid on exchanges through the
network only when the higher of the two heads reaches the crown
elevation \f$z_{inv} + D_{full}\f$. A Hermite smoothstep over a 5 cm band
above the crown opens the exchange, and the effective area transitions
smoothly from the inlet area to twice it over the same scale as the node
surcharges.

**Source-side wet/dry ramps.** \f$Q\f$ is multiplied by a smoothstep on the
*source* side's depth relative to `DRY_DEPTH`, so a drain self-limits to
zero as the cell empties and a spill self-limits as the node empties.
This replaces a held-flux availability cap and is what makes the
exchange stable inside the solver's inner loop rather than only across
a window.

The exchange is evaluated **live, at tier-0 cadence**, against the 2D
heads each tier-0 substep starts from (the surface that substep's face
fluxes read) and the routing step's 1D heads, and \f$\int Q\,dt\f$ is
accumulated exactly per point. Two hard caps make the ledger
unfalsifiable: a drain may take at most \f$\beta\f$ of the source cell's
volume per substep, and a spill draws against a per-node budget of the
water the node holds above its rim for the whole advance — so the same
water cannot spill twice within a routing step. Under dynamic wave that
budget is the pond the node's depth holds (depth above the rim times the
pond area the depth update uses), not the node's booked volume: the booked
volume is a running sum of the step volume changes and can drift away from
the depth, which is the state the next routing step starts from.

The 2D head at a coupling point is not simply a cell head. Vertex-coupled
points use a **wet-masked, depth-weighted mean** of the incident cells'
free surfaces under the VFR closure: a manhole vertex is commonly
carved below the surrounding terrain, and a geometric average over
incident cells would read dry-cell bed elevations as a water surface and
pin the exchange at a phantom head from the first step.

Under dynamic wave routing the exchange would otherwise be a
zero-sensitivity explicit source in the node continuity equation, which
churns the Picard iteration. The head sensitivity

| | | | |
|---|---|---|---|
| \f[G = -\frac{\partial Q}{\partial h_{1D}} = C_{d}A_{eff}\sqrt{2g}\ \varphi'\!\left(\lvert\Delta h\rvert\right)\cdot(\text{gate})\cdot(\text{ramp}) \ \ge\ 0\f] | | (9-19) | |

is scattered into the node's \f$\sum dQ/dH\f$ denominator each iteration.
The gate and ramp derivatives are deliberately dropped so the term can
only be positive — a pure damping contribution, never a destabilizing
one.

Exchange volumes reach the 1D side through the lateral-inflow **delivery
queue**, drained at a uniform rate over the batch span rather than as a
single-step pulse.

#### Regime-aware exchange and fine-scale ponding {#hydraulics_ref_regime_exchange}

`COUPLING_LAW WEIR_ORIFICE` combines free and submerged weir control with
orifice control. Heads and geometry are evaluated in metres; Q > 0 denotes
surface-to-network flow. With crest z, surface head h2, network head h1,
surface depth hs = max(h2-z,0), crest perimeter L and opening area A:

- Free drainage uses Qw = (2/3) Cw L sqrt(2g) hs phi(hs).
- Submerged drainage uses Qw = Csw L sqrt(2g) hs phi(h2-h1).
- Inward orifice control uses Qo = Coi A sqrt(2g) phi(hs), or the
  submerged head difference. The drainage rate is the p-norm minimum
  `(Qw^-16 + Qo^-16)^(-1/16)`. It is no greater than either control and is
  about 4.2% below either when the two are equal.
- Outward flow uses an orifice rate with coefficient Coo and blends the
  dry-surface head h1-z into the wet-surface difference h1-h2.

The free/submerged transition is smoothed over the band of sewer heads from
ε below the crest to the crest, ε the regularization head below (`H_EPS`): a
manhole full to its rim passes no free nappe, so the weir is drowned once the
sewer head reaches the crest (Rubinato et al. measured their h_p = Z_crest row
as a submerged weir, about a fifth of the free rate: 0.22 measured, 0.20 by
their Eq. 1) and free once that head stands
ε lower. Up to the crest the submerged forms take the crest as their
downstream level, and over the ε/4 above it they ease onto the sewer head
through a C¹ clip, so the drain never rises with the sewer head nor falls with
the surface head. Before 27 November 2026 the band sat above the crest, over
a tenth of the surface depth, and a sewer head at the crest drained at the
free rate.
The regularised root phi equals sqrt(x) above its head threshold and is
quadratic below, with a finite derivative at zero. The threshold is 0.02 m
unless a node authors `H_EPS` (a length in project units). That is a
numerical regularization scale at the field scale, and it is large relative
to the heads of the Rubinato laboratory rig: at the rig's 7.7 mm head
differences the default root reads 0.81 of sqrt(x), and the routed model's
submerged-weir drains stood at 0.76 to 0.81 of the paper's equation at the
model's own heads until the test decks set `H_EPS` to 0.02/6, the scale the
isolated law test had always used.

The dynamic-wave head sensitivity is a nonnegative damping approximation:
blend-weight and availability-ramp derivatives are dropped. It should not
be described as the exact derivative of the blended expression.

| Preset | Cw | Csw | Coi | Coo |
|---|---|---|---|---|
| DEFAULT | 0.540 | 0.360 | 0.167 | 0.160 |
| RUBINATO2017 | 0.540 | 0.056 | 0.167 | 0.160 |
| RUBINATO2017_LOWER | 0.493 | 0.055 | 0.160 | 0.159 |
| RUBINATO2017_UPPER | 0.587 | 0.057 | 0.174 | 0.161 |

These are implementation presets, not four independently calibrated
physical regimes. Rubinato et al. calibrated free drainage (S1), submerged
weir drainage (S2), wet outward orifice flow (S3, expected 0.167) and dry
outward flow (S4, expected 0.160). The implementation uses Coo = 0.160 for
both outward cases. Coi is borrowed by analogy; inward orifice flow was not
calibrated in that paper. The default Csw = (2/3) Cw is a continuity choice,
not the paper's submerged-weir calibration. Per-node coefficients override
the selected preset; authored mapping-row Cd/Area can override the orifice
terms and opening geometry.

Figure 9-7 draws the law for the default 1.2 m manhole (\f$A\f$ = 1.131 m²,
\f$L\f$ = 3.770 m). In free drainage the weir is the smaller control below a
surface depth of 0.139 m (0.116 \f$D\f$) and the orifice above it; where the
two cross, the blend is \f$2^{-1/16}\f$ = 0.958 of either. Once the network
head rises past the crest the presets part: with the surface 0.30 m and the
network 0.15 m over the crest, `DEFAULT` drains 0.324 m³/s, where the orifice
governs, and `RUBINATO2017` drains 0.109 m³/s, where its small submerged-weir
coefficient governs. Spill uses Coo alone, which the two presets share.

![Figure 9-7 The WEIR_ORIFICE exchange law of a 1.2 m manhole](figures/png/hydraulics_ch9_weir_orifice_exchange.png)

*Figure 9-7 The WEIR_ORIFICE exchange law of the default 1.2 m manhole: (a) free drainage against the surface depth over the crest, (b) drainage and spill against the head difference with the surface held 0.30 m over the crest, DEFAULT against RUBINATO2017, and (c) the regularized root. Discharge in m³/s, heads in m; synthetic, the engine's law evaluated directly.*

`COUPLING_HEAD CELL`, `VERTEX` and `STENCIL_WET_MEAN` select different head
representations. The wet stencil excludes dry bed elevations from a water
surface estimate; it is not the same as averaging all numerical cells
within a circular opening, as in the paper's HMho construction.

`[2D_NODE_COUPLING]` describes node eligibility and structure geometry before
mesh mapping. `NONE` excludes a node; `MANHOLE`, `GRATE`, `CURB`, `OPEN` and
`OUTFALL` distinguish the applicable geometry or boundary treatment.
Geometry is authored in project length/area units and converted at routing.

For non-storage coupled junctions, `COUPLING_POND_MODE FOOTPRINT`, `CHAMBER`
and `TRACKING` select the effective above-rim storage. The smoothed area
transition lies above the rim. Storage nodes retain their storage curves.
`COUPLING_EQUALIZE` bounds the 1D-side exchange over the interval for which
its head is held, \f$|Q| \le |\Delta h| A_1/T\f$ with \f$T\f$ the coupling
window; the surface state evolves within that interval. \f$A_1\f$ is the
area over which the node's head answers an inflow held for the window, the
largest of four:

\f[
A_1 = \max\left(A_{min},\; A_{pond},\; A_{stor},\; A_n + \theta\,T\,K\right),
\qquad K = \max\Bigl(0,\; \sum_{links}\frac{\partial Q}{\partial h} -
\frac{\partial Q_c}{\partial h}\Bigr)
\f]

\f$A_{min}\f$ is `MIN_SURFAREA`, \f$A_{pond}\f$ the node's pond area above
its rim, \f$A_{stor}\f$ a storage node's own surface area at its current depth
while it is below its rim (zero for any other node; engines before
6.0.0-alpha.4 left it out, and capped a storage node below its rim as a tank of
area \f$A_{min}\f$ whatever its size), and the last term the node's own response as the dynamic wave
solver last computed it: \f$A_n\f$ the surface area it gives the node (a
storage node's own surface, a junction's \f$A_{min}\f$ or slot area),
\f$K\f$ the flow its links carry away per unit of head (the exchange's own
sensitivity \f$\partial Q_c/\partial h\f$ taken out), and \f$\theta\f$
the solver's time weighting, 1/2 with a free surface and rising to 1 as the
junction surcharges. The last term is zero under a routing method other than
dynamic wave and before the first routing step. Storage nodes carry it since
2027-01-01: before, a storage node at or above its rim, where \f$A_{stor}\f$
stops, fell back to \f$A_{min}\f$, and at coarse routing steps the cap rather
than the exchange law set the spill of a manhole modelled as a `STORAGE`
node (the S3 and S4 rows of the @ref hydraulics_ref_rubinato2017 "Rubinato
comparison" at a 0.5 s step).

Without the last term a manhole below its rim is sized as a closed tank of
area \f$A_{min}\f$, although water entering it leaves through its pipes. The
cap then admits a fraction of what the pipes carry, and stops binding once the
manhole reaches its rim and \f$A_{pond}\f$ takes over, so a manhole under
standing water had two stable conditions and a small disturbance chose
between them. Engines before December 2026 behave that way: on a 7.5-hour
Bellinge interval eight runs that differed only in report step and groundwater
clock ended in three pipe states, up to 0.38 m apart in run-average depth at
43 nodes; with the last term they agree within 0.05 m at every node.

The cap is not a proof that a frozen two-reservoir equilibrium is never
crossed. Availability budgets still prevent spending donor water twice.
It is on by default for every junction coupling (before 2026-11-21 only for
`WEIR_ORIFICE`). Without it a junction sitting at its rim under the orifice law
drains and spills back in turn: on the Bellinge groundwater-quality storm
(04:30 to 06:30, `COUPLING_AREA AUTO`) the overflow chamber G70F62X reversed
in 108 of 246 coupling windows, and the network exchanged 72 ML drained and
246 ML spilled for a net of 174 ML spilled. With the cap it reverses in 7, the
gross exchange falls to 55 and 233 ML, the net is 178 ML, and the surface
depths differ by a relative L2 of 0.016 (two cells' maximum depth by more than
5 cm). Those figures predate the response term. With it the cap passes more:
on the 7.5-hour interval the network exchanges 84 ML drained and 153 ML
spilled, against 67 to 74 and 137 to 144 ML before and 118 to 121 and 185 to
188 ML with the cap off.

#### Node configuration, defaults and mesh registration {#hydraulics_node_coupling_configuration}

A coupling configuration has three independent inputs: `[2D_NODE_COUPLING]`
selects the eligible structure and optional node overrides; a vertex/cell map
selects its position on the surface; `[2D_OPTIONS]` supplies global law and
numerical defaults. A node setting alone creates no hydraulic exchange. A
`NONE` node is excluded even if an old map still names it; initialization warns
about ignored rows. An explicitly eligible node without a map also produces a
warning. Node overrides persist independently of mesh regeneration.

| Node class | Default without an authored row | Allowed explicit structures |
| --- | --- | --- |
| Ordinary junction, divider | `MANHOLE` | `NONE`, `MANHOLE`, `GRATE`, `CURB` |
| Inlet or virtual junction | `NONE` | `NONE`, `MANHOLE`, `GRATE`, `CURB` (explicit enabling requires a deliberate hydraulic representation) |
| Storage | `OPEN` | `NONE`, `MANHOLE`, `GRATE`, `CURB`, `OPEN` |
| Outfall | `OUTFALL` | `NONE`, `OUTFALL` |

An inlet junction already receives street drainage through its inlet
representation; its default avoids adding a second surface route. A virtual
junction is a conduit split point without a physical rim. `OPEN` uses storage
geometry; `OUTFALL` follows the link/tailwater exchange described in §9.7.2,
not the junction weir/orifice law.

Each row is `NodeID TYPE KEY=value ...`. Omitted parameters inherit the defaults
below. Clearing an override differs from entering zero. Node lengths are in
project length units (m for SI flow units; ft for US flow units) and node areas
in their square. An SI mesh tag (`;; UNITS: SI (m)`) does not convert these node inputs to metres on
a US project. By contrast, map-row areas follow the mesh units. Coefficients and
lid fractions are dimensionless in the exchange equations used in this chapter;
tailwater relaxation is in seconds.

| Parameter | Interpretation, range and default |
| --- | --- |
| `D` | Positive opening diameter; default 1.2 m or 4 ft. A manhole starts with \f$A=\pi D^2/4\f$, \f$L=\pi D\f$ |
| `AREA` | Positive hydraulic opening area. For `MANHOLE`, replaces the diameter area; for `GRATE`/`CURB`, supplies opening area (fallback: authored map area, then diameter area). For `OPEN`, overrides storage surface area at full depth |
| `PERIMETER` | Positive effective weir length. Overrides derived length. Without it, `GRATE`/`CURB` use \f$4\sqrt A\f$, `OPEN` uses \f$\sqrt{4\pi A}\f$, and `MANHOLE` uses \f$\pi D\f$ |
| `CHAMBER_AREA` | Positive chamber plan area. Under `WEIR_ORIFICE`, defaults to resolved opening area before lid scaling; under `ORIFICE`, defaults to the map area at structure resolution. Used by chamber/tracking storage treatment; storage-node curves remain authoritative |
| `LID_OPEN_FRACTION` | In (0,1], default 1. Scales resolved opening area and weir length, not chamber area. A zero value is invalid; use `NONE` for no exchange |
| `CREST` | `NODE_RIM` default: invert + full depth. `MESH_BED`: mapped vertex bed or cell-centroid bed. `MAX` or `MIN`: maximum/minimum of those elevations |
| `LAW` | `ORIFICE` or `WEIR_ORIFICE`; absent inherits global `COUPLING_LAW`. Orifice mode retains map/global Cd and area; the weir geometry/crest/preset inputs do not redefine it |
| `COEFFS` | `DEFAULT`, `RUBINATO2017`, `RUBINATO2017_LOWER`, `RUBINATO2017_UPPER`; absent inherits the global preset, subject to the `OPEN` rule below |
| `CW`, `CSW` | Positive overrides for free-weir and submerged-weir drainage coefficients |
| `H_EPS` | Positive regularization head of the law's root, project length units; default 0.02 m. Scale it with the structure on a laboratory rig |
| `COI`, `COO` | Positive overrides for surface-to-sewer and sewer-to-surface orifice coefficients |
| `SPREAD` | Outfalls only: nonnegative discharge radius, default 0. Expands receivers to connected cells within the radius that are wet or below/equal to the highest original receiving bed; discharge is area weighted. Withdrawal uses original donor reservations |
| `BLOWOUT_DURATION` | Nonnegative time a blown-out sealed lid stays open, seconds or `HH:MM[:SS]`; default `[2D_OPTIONS] COUPLING_BLOWOUT_DURATION` (24:00:00). 0 never caps the lid again. Applies only to a node with SurDepth > 0 (see *Sealed lids and blowouts* below); not to outfalls |
| `TAILWATER_RELAX` | Outfalls only: nonnegative relaxation time, default 0. Cached head updates by \f$h_{tw}\leftarrow h_{tw}+\min(1,\Delta t/\tau)(h_{2D}-h_{tw})\f$ for positive τ; zero applies the current surface head immediately. First initialization uses the surface head |

For `WEIR_ORIFICE`, coefficient resolution uses the following values before
individual overrides:

| Preset | CW | CSW | COI | COO |
| --- | ---: | ---: | ---: | ---: |
| `DEFAULT` | 0.540 | 2CW/3 = 0.360 | 0.167 | 0.160 |
| `RUBINATO2017` | 0.540 | 0.056 | 0.167 | 0.160 |
| `RUBINATO2017_LOWER` | 0.493 | 0.055 | 0.160 | 0.159 |
| `RUBINATO2017_UPPER` | 0.587 | 0.057 | 0.174 | 0.161 |
| `OPEN` with no node `COEFFS` override | 1 | 2/3 | 1 | 1 |

`OPEN` applies its special coefficients even when the global preset differs;
a node `COEFFS` override selects a preset explicitly. Individual CW/CSW/COI/COO
then override the result. With `DEFAULT` or the special `OPEN` rule, CSW is
computed as 2CW/3 after any CW override, unless CSW is explicitly supplied.
The Rubinato ranges are laboratory coefficient alternatives, not confidence
bounds on predictions at another site. The low experimental CSW is not the
continuous-join DEFAULT value; see the comparison's limitations.

Finally, an authored map-row Cd overrides both COI and COO, and an authored
map-row area overrides the resolved opening area. The perimeter is derived
before this final area override; changing only map area does not resize an
independently derived/authored perimeter. Chamber area defaults from the final
opening area before lid scaling unless explicitly supplied. Thus a map inherited
from a legacy model can mask changes to a node's coefficients or opening area.
`COUPLING_AREA AUTO` applies only to `ORIFICE`: it derives 1.25 times the largest
connected-conduit area, bounded to 0.05–2.0 m², where a positive conduit area is
available. `WEIR_ORIFICE` retains its structure geometry.

In SWMMVis, set **2D Coupleable**, the structure and its parameters in node
properties or the node attribute table. **NO** authors `NONE`; **YES** restores
the class default (or explicit `MANHOLE` when that default is `NONE`). Switching
structure/eligibility clears prior structure parameters; Undo restores the full
state. Blank editors restore inheritance; the table displays `NULL` for an
unauthored numeric override. Node-table booleans display YES/NO
and support single-value/selected-row paste; spreadsheet blocks can supply
multiple geometry values. Set type before pasting parameters.

During mesh generation, **1D geometry influence** controls Steiner points and
constraints, while **Map model nodes to the mesh after generation** independently
runs spatial registration. **Map only coupleable nodes** normally stays on;
**Set coupleable…** edits the candidate set. Coincident nodes map to vertices;
other in-domain nodes map to containing cells. Nodes not pinned because of
minimum separation remain available for cell mapping. Outside nodes are reported.

**Mesh 2D → Remap 1D↔2D** previews Current/Proposed mappings and |rim − bed|.
Preserve existing retains eligible mappings and fills missing ones; Clear &
rebuild remaps by coordinate, retaining Cd/Area for a node returning to the same
location. Apply records undoable edits. Use this after remeshing or changing
coordinates; a node attribute edit alone does not relocate its map. The mapper
leaves new Cd/Area fields unauthored when the *global* law is WEIR_ORIFICE;
per-node law changes alone do not remove existing map overrides.

Neither a selected structure nor a fine mesh guarantees experimental accuracy.
Verify opening dimensions and rim/terrain datum, inspect map overrides, compare
routing timesteps and check continuity and exchange hydrographs. Head-sampling
stencils and delivery cells are numerical supports; they do not automatically
represent a spatial average over the physical opening footprint.

#### Sealed lids and blowouts {#hydraulics_ref_sealed_lids}

A 2D-coupled `MANHOLE`, `GRATE` or `CURB` node with a surcharge depth
(`SurDepth` > 0 in `[JUNCTIONS]` or `[STORAGE]`) starts with a **sealed lid**.
An `OPEN` structure (the default for a storage node) has no lid: its SurDepth
is ignored with a WARNING and it ponds and exchanges at the rim, as every
coupled node did before sealed lids.
While sealed it neither ponds on its mesh footprint nor exchanges water with
the mesh in either direction: it surcharges like a sealed junction up to
rim + SurDepth. When its depth reaches full depth + SurDepth the lid **blows
out**: the head drops to the rim, and from that routing step on the node ponds
on its footprint and exchanges at the rim under its exchange law, as an
uncapped node does. The lid stays blown out for the node's `BLOWOUT_DURATION`
(else `COUPLING_BLOWOUT_DURATION`, 24 h by default; 0 never caps it again).
At the end of that time the lid is **capped** again, exactly then and whatever
the head: from that routing step on the node neither ponds nor exchanges, and
its depth stays as the pressure head of a sealed junction. The water ponded
above the rim at that moment leaves the node before the step and lands on the
node's coupling cells (spread by cell area, at the node's concentrations); the
1D balance books it as coupling outflow (as flooding under
`COUPLING_IN_FLOODING`) and the 2D balance as 1D-to-2D coupling inflow. Under
FV the node pays the pond from its own state and takes the head its remaining
volume stands for. Exchange already queued for the node still arrives, and a
head that reaches rim + SurDepth again blows the lid out again; each blowout is
counted. A node with SurDepth = 0 takes none of these paths and runs exactly as
before.

Initialization lists the sealed-lid nodes in a NOTE. During a run,
`swmm_node_get_2d_lid_state()` and `swmm_node_get_2d_lid_states_bulk()` give
each node's state (0 no sealed lid, 1 sealed, 2 blown out), the time it has
been blown out and the time left before it is capped. The status
report and the 2D results file record the lids (§9.9). Router checkpoints
carry the lid states, timers and statistics, and refuse a checkpoint written
under other lid nodes, SurDepths or blowout durations; live and material-pair
checkpoints refuse a model with sealed lids. Split execution advances the lids
on the network side and hands their states to the surface each phase; the JSON
split packet carries the lid nodes, durations and states in its geometry and
the states and capped-pond releases in each request.

#### Laboratory comparison and qualification

The accompanying @ref hydraulics_ref_rubinato2017 "Rubinato comparison" compares all 36 steady
measurements with the bare paper equations, a junction reconstruction and
an actual-shaft-storage sensitivity. It preserves the fit, continuity,
head residuals and successive-window drift separately. The paper's printed
regression slopes have nonzero intercepts; matching the slopes does not
establish absolute flow agreement.

The nine transient demonstration shapes use Table 1 peak ratios and
durations. Their boundary forcing is synthetic and must not be labelled
validation against the measured events or Figure 11. The 0.0125 m local
mesh check demonstrates that the equalisation cap does not choke exchange;
it does not establish mesh convergence or footprint-resolved delivery.
The current comparison is a qualified numerical example. It does not
support an experimental validation claim.

Reference: Rubinato et al. (2017), *Journal of Hydrology* 552, 421-432,
[doi:10.1016/j.jhydrol.2017.06.024](https://doi.org/10.1016/j.jhydrol.2017.06.024).


@subpage hydraulics_ref_rubinato2017 — measured steady comparisons, synthetic events, report and example downloads.

### 9.7.2 Outfalls

An outfall coupled to the mesh works in both directions.

Before each 1D routing step, surface cells reserve water for their coupled
outfalls. If \f$m_i\f$ outfall footprints share cell \f$i\f$, each receives
\f$\max(V_i,0)/m_i\f$. The reservations of an outfall are summed to
\f$B_o\f$ and divided among its \f$d_o\f$ incident hydraulic links. Each
link's surface-to-pipe discharge is bounded by
\f$B_o/(d_o\Delta t)\f$ (converted from m³/s to ft³/s). The dynamic-wave
solver applies this bound before node continuity; the finite-volume solver
applies it to the boundary mass flux before either side integrates it.
Positive pipe-to-surface discharge is not restricted by this donor bound.

After routing, the **accepted** net volume is transferred once. A withdrawal
uses the same per-cell reservations, proportional to their available water;
a discharge is distributed by cell area. The cell volumes and the outfall
ledger receive identical increments. The transfer precedes surface routing,
infiltration, evaporation and live junction exchange, so those processes
cannot spend water already withdrawn by an outfall. Transported surface mass
is removed in the same fraction as the donated water. Every routing step is
booked in its actual direction, including when `COUPLING_SYNC` batches several
surface steps. Reversals within a batch therefore retain both the incoming
and outgoing totals; the current stored-volume total includes each transfer.

This is a conservative, first-order split exchange. Equal reservation shares
can restrict one active outlet while another leaves its share unused; unused
water remains on the surface and becomes available in the next routing step.
Time-step refinement is still needed to assess exchange accuracy. Availability
limiting is not a substitute for that accuracy check. Previously the code
capped a stencil-wide request and then scattered a held sink with different
weights; individual cells could reject that sink while the ledger booked the
full request. That is not a conservative transfer.

Inward, the 2D surface acts as **dynamic tailwater**. The 2D stage at
the coupling point is cached, and the outfall's boundary condition
becomes \f$\max(h_{standard}, h_{2D})\f$, applied inside the dynamic-wave
iteration so it survives every Picard pass. Flap gates are honoured:
the gate decision is made where the current \f$h_{standard}\f$ is visible.

The wet/dry gate here is keyed on depth *in excess of* `DRY_DEPTH`,
not on depth. The reason is specific: a draining cell comes to rest at a
film at or just below `DRY_DEPTH`, which the solver treats as immovable.
A ramp keyed on depth alone would read ≈ 1 at that resting film and pin
the outfall at a tailwater it can never drain below — a deadlock in
which the pipe cannot discharge and the cell cannot dry.

An outfall with **no incident hydraulic link** — one that only subcatchments,
`[INFLOWS]`, dry-weather flow, RDII, groundwater, LID drains or the API feed —
couples one way. Its net inflow each routing step is delivered to its cells
exactly as a pipe discharge is (by area, SPREAD receivers included, with the
node's mixed concentration), but nothing is reserved for it
(\f$d_o = 0\f$, so its withdrawal bound is zero), the surface stage is not
cached as its tailwater, and a negative net inflow is not drawn from the
mesh. The report carries one warning per such outfall naming the one-way
coupling, its depth stays the 1D free-outfall value, and its row in the 2D
Outfall Tailwater Summary is marked `discharge only`. Before 2026-12 these
mappings were ignored, which lost the runoff of a subcatchment draining
straight onto the mesh through an outfall.

### 9.7.3 Cadence

By default the two domains **co-advance every routing step**: the 2D
solver advances over exactly \f$[t, t+\Delta t]\f$, and exchange volumes
reach the 1D side with at most one routing step of lag. This keeps
fill-and-spill coupling free of the batch-delay ringing that a longer
exchange interval produces at weir and culvert ponds.

`COUPLING_SYNC` batches the 2D advance over a longer span (clamped to
between one routing step and 60 s). It is a run-time lever for large
meshes, where per-routing-step advances degenerate into the tail
handling of §9.5.6, and it should be understood as trading accuracy for
speed: the held-exchange error grows with the span.

### 9.7.4 Units

The 2D solver runs internally in SI — metres, m³, m³/s, \f$g = 9.80665\f$.
The 1D engine always computes internally in **feet**, for every project,
US or metric: its reader converts metric input to feet on load and
converts back only at the display boundary. The 1D↔2D coupling factors
are therefore always the feet–metres conversion, independent of
`FLOW_UNITS`.

The mesh is different: it is authored in the project's display length
units, so it is scaled to SI on load for US projects and left alone for
metric ones. A mesh file may declare `;; UNITS: SI (m)` to assert it is
already metric regardless of `FLOW_UNITS`. Boundary stages share the
mesh's datum and scale with it; boundary flows scale with `FLOW_UNITS`.

Getting this wrong is silent and severe — an earlier version tied the
coupling factors to `FLOW_UNITS`, which collapsed them to 1.0 on metric
projects and left every coupled head off by 3.28× and every exchanged
volume off by 35×.

### 9.7.5 The exchange algorithm step by step

**Parameters.** Each coupling point carries the SWMM node index, the
discharge coefficient \f$C_d\f$ (default `COUPLING_CD`, 0.65), the
exchange area \f$A\f$ and, for outfalls, the flap-gate flag. A vertex row
that authors no area defaults to 1.0 in mesh area units (scaled to m²
with the mesh); with `COUPLING_AREA AUTO`, unauthored areas are
derived at resolve time as \f$\mathrm{clamp}(1.25 \times A_{conduit,max},\ 0.05,\ 2.0)\f$ m², where \f$A_{conduit,max}\f$ is the
full-flow area of the largest conduit connected to the node. A
vertex-coupled point records the first triangle incident on its
vertex as its host cell; that cell is pinned to tier 0 (§9.5.6).

**The regularized exchange law.** The pieces of (9-18), with all heads
in the 2D metre frame (\f$h_{1D} = 0.3048 \times\f$ the node head, crown
\f$z_{cr} = 0.3048 \times (z_{inv} + D_{full})\f$, \f$h_{max} = \max(h_{1D}, h_{2D})\f$) and \f$\varepsilon_o = 0.02\f$ m:

| | | | |
|---|---|---|---|
| \f[\varphi(x) = \sqrt{x}\f] | \f$x \ge \varepsilon_{o}\f$ | (9-27a) | |
| \f[\varphi(x) = \frac{3\,x}{2\sqrt{\varepsilon_{o}}} - \frac{x^{2}}{2\,\varepsilon_{o}^{3/2}}\f] | \f$0 \le x < \varepsilon_{o}\f$ | (9-27b) | |

which matches \f$\sqrt{x}\f$ in value and slope at \f$\varepsilon_o\f$ and has
the finite slope \f$3/(2\sqrt{\varepsilon_o})\f$ at zero. The effective
area grows linearly from the inlet area at the crown to twice it 5 cm
above,

| | | | |
|---|---|---|---|
| \f[A_{eff} = A\left\lbrack 1 + \min\!\left( 1,\ \frac{h_{max} - z_{cr}}{0.05} \right) \right\rbrack\f] | \f$h_{max} \ge z_{cr}\f$; else \f$A_{eff} = A\f$ | (9-28) | |

and the capped-pipe gate and the wet/dry ramps multiply the orifice
flow by cubic Hermite smoothsteps over the same scales,

| | | | |
|---|---|---|---|
| \f[Q \leftarrow Q\,\sigma(c), \qquad c = \mathrm{clamp}\!\left( \frac{h_{max} - z_{cr}}{0.05},\ 0,\ 1 \right)\f] | gate | (9-29a) | |
| \f[Q \leftarrow Q\,\sigma\!\left( \mathrm{clamp}\!\left( d_{src}/h_{dry},\ 0,\ 1 \right) \right)\f] | wet/dry ramp | (9-29b) | |

with \f$\sigma(t) = t^2(3 - 2t)\f$ and \f$h_{dry} =\f$ `DRY_DEPTH`. The gate
reads exactly zero at the crown, so a capped node exchanges nothing
until one side surcharges past it. For a drain (\f$Q > 0\f$) the source
depth \f$d_{src}\f$ is the maximum depth over the vertex stencil (or the
single cell for centroid coupling); for a spill it is the node depth,
converted. The driving head \f$h_{2D}\f$ is the wet-masked, depth-weighted
stencil mean under the VFR closure, the pseudo-Laplacian vertex head
under `FLAT`, and the cell head for centroid coupling.

**Caps.** Inside the marcher, at each tier-0 substep of length
\f$\Delta t_0\f$:

| | | | |
|---|---|---|---|
| \f[Q_{drain} \le \frac{\beta \max(V_{c}, 0)}{\Delta t_{0}}\f] | drain | (9-30a) | |
| \f[\lvert Q_{spill} \rvert\,\Delta t_{0} \le V_{spill}\,f_{v} - D_{node}\f] | spill | (9-30b) | |
| \f[V_{spill} = V_{pond} + T\,\max\bigl(0,\; Q_{in} - Q_{out} - Q_{x} + x\,\theta \textstyle\sum \partial Q/\partial H\bigr)\f] | spill budget | (9-30c) | |

where \f$\beta = 0.8\f$, \f$V_c\f$ is the live coupling-cell volume, \f$f_v\f$ the
ft³-to-m³ factor and \f$D_{node}\f$ the volume already drawn from that node
during the current advance — the same water cannot spill twice within a
routing step. The capped \f$Q\,\Delta t_0\f$ is applied directly to the
coupling cell's volume (floored at zero) and accumulated into the point's
ledger \f$\int Q\,dt\f$.

The spill budget \f$V_{spill}\f$ is what the node can give over the advance of
length \f$T\f$ while its head falls from \f$x\f$ above the rim to the rim, as
the router publishes it at the start of the routing step. \f$V_{pond}\f$ is the
pond the node holds above its rim (its depth above the rim times the
`COUPLING_POND_MODE` area; never the storage below the rim, which a spill at
the rim cannot reach). The bracket is what reaches the node meanwhile, from
the node's continuity \f$A\,dx = (Q_{net} - Q_{spill})\,dt\f$ with the links
answering the head: its inflow less its outflow at the last routing step,
without the exchange \f$Q_x\f$ itself, and what the links add as the head
falls, \f$\theta \sum \partial Q/\partial H\f$ being the junction response the
`COUPLING_EQUALIZE` cap uses (zero on a storage node). A node that its
links drain faster than they would refill it keeps the pond as its budget,
and a node at or below its rim has none. Dynamic wave routing only; the other routing models
budget a spill by the node's stored volume above its rim.

The shortfall — what (9-27)–(9-29) asked for and (9-30b) withheld — is
summed per node over the run and printed as the **Coupled Node Spill Cap
Summary** (the volumes asked and withheld, the share withheld, the routing
steps where the budget bound and the first of them), with a `WARNING` when
a node lost 5 % or more of what was asked; `swmm_2d_get_node_spill_withheld_bulk`
returns the withheld volumes. A node whose law asks for more than it holds
and receives is withheld correctly: its head is held up by the routing step,
and its spill follows its supply. Before the supply terms of (9-30c) the
budget was the pond alone, and a node refilled within the step — held above
its rim by a downstream stage or by its inflow — spilled at most its pond
per step, so its steady spill grew with `ROUTING_STEP` (issue #357).

**Where the law is evaluated.** The law (9-27)–(9-29) is evaluated once per
tier-0 substep on the surface the substep starts from, \f$U^{n}\f$, before
any cell moves, and applied after the cells and boundary of that substep
have moved, so the cell update is

| | | | |
|---|---|---|---|
| \f[V^{n+1} = V^{n} - \Delta t_{0}\sum_{f} F_{f}(U^{n}) - \Delta t_{0}\,Q(U^{n})\f] | | (9-30d) | |

with the caps (9-30a)–(9-30b) acting on the water the cell and the node
hold when the exchange is applied. A steady exchange then satisfies
\f$\sum_f F_f(U) + Q(U) = 0\f$ with the fluxes and the law on one surface,
whatever the substep, the tier of the neighbouring cells and the routing
step. Evaluated after the cell update instead, the law read a receiving
cell one substep of outflow low (and a draining cell one substep of inflow
high): on the reconstructed Rubinato steady cases S3 and S4, where the
3.6 l/s spill lands on one 0.02 m² cell, that cell swung between 23 and
31 mm of water within every substep and the steady spill came out 6 % and
9 % above its small-substep limit at the stability-limit substep. Because
`ROUTING_STEP` changes the substeps the 2D solver takes, the same error
showed as a 2 to 3 % dependence of the spill on the routing step (issue
#357). A second-order stage evaluates the law at the state the stage
starts from for the same reason.

Under `ORDER2_TIME_SCHEME HANCOCK` the faces read traces that each cell's
own limited gradients have advanced half a step (§9.5.6). At a coupling
point those gradients cannot hold the divergence a point source or sink
makes, and the predictor carries no source: it advanced a spilling cell
by half a substep of outflow with no spill to balance it, so the faces
read that cell low by an amount that grew with the substep. With the law
evaluated as above and the predictor as it was, the steady spill on S3
and S4 was 2 % and 3.5 % under its small-substep limit at the
stability-limit substep. A cell whose law asks for an exchange in a
substep therefore takes no half-step advance in that substep: its traces
stay those of \f$U^{n}\f$, which is what the full predictor gives when the
exchange is steady. HANCOCK then gives the same steady spill at every
substep, and the same as RK2 (1.132 and 1.161 m³ over 300 s on S3 and S4,
against 1.073 and 1.077 m³ at first order on the same 0.2 m mesh).

**One routing step, in order:**

1. *Pre-routing.* For every coupled outfall, cache the 2D stage — the
   head of the deepest cell in the vertex stencil, converted to feet —
   and a wet/dry factor \f$\sigma(\mathrm{clamp}((d_{2D} - h_{dry})/h_{dry}, 0, 1))\f$ keyed on depth in excess of `DRY_DEPTH`
   (§9.7.2). The outfall boundary logic applies
   \f$\max(h_{standard}, h_{2D})\f$ inside every dynamic-wave iteration,
   blending by the cached factor and honouring flap gates. Reserve donor
   volumes and publish the per-link withdrawal limits described in §9.7.2.
2. *1D routing.* Each coupled junction's head sensitivity \f$G\f$ of
   (9-19) is scattered into the node's \f$\sum dQ/dH\f$ denominator every
   iteration (converted by \f$f_{Q,2D \to 1D} \times f_{L,1D \to 2D}\f$,
   m³/s per m to ft³/s per ft). The previous batch's junction
   exchange volumes drain from the delivery queue as a uniform
   lateral-inflow rate over the batch span.
3. *Post-routing.* Transfer the accepted outfall volume once and update
   the affected cell volumes and heads. The routing step's span joins the pending batch;
   when the pending span reaches the sync span (one routing step by
   default; `COUPLING_SYNC` clamps to between one routing step and
   60 s) the co-advance batch fires:
   1. Save the batch-start state for surface diagnostics.
   2. Outfall volumes have already been transferred after each 1D routing
      step using the pre-routing reservations (§9.7.2). Do not reinject them
      as held `coupling_flux` sources or rebook their already applied ledger.
   3. Refresh rainfall, evaporation and forcing overrides on a 30 s
      cadence (immediately when the forcing API has marked the state
      dirty); resolve boundary time series and rating curves every
      step.
   4. Advance the marcher over the batch. Junction exchange is
      evaluated live at tier-0 cadence — Eq. (9-18) with
      (9-27)–(9-30) against the 2D surface each tier-0 substep starts
      from and the 1D heads frozen at batch start — and applied when the
      cells of that substep have moved (9-30d).
   5. Book the ledgers: each point's \f$\int Q\,dt\f$ converts by
      \f$f_{Q,2D \to 1D}\f$ into the per-node exchange volume; the batch's
      boundary-edge volumes accumulate from the published window-mean
      fluxes; the 2D mass balance then ingests rainfall, evaporation,
      junction and boundary terms, alongside the outfall terms already
      booked per routing step — every one the applied (post-cap) volume.
   6. Move the junction volumes to the delivery queue for step 2 of
      the following batch, clear one-shot forcings, and reset the
      window accumulators.

Figure 7-1 of the Engine Manual (@ref engine_manual_2d_cpu) replays steps
2 and 6 for one junction: the batch booking, the uniform drain of the
delivery queue, and the pending volume that closes
delivered + pending = out − in.

**Forcing override surface.** The C API can replace or augment the
computed exchange per cell: `swmm_2d_force_coupling_flux(engine, idx,
value, mode, persist)` prescribes a coupling rate (m/s, positive into
the 2D domain) with `mode` selecting override or add and `persist`
selecting one-shot or persistent application; `swmm_2d_force_rainfall`
/ `swmm_2d_force_evap` (and their `_uniform` variants) do the same for
the meteorological sources, and `swmm_2d_force_clear_all` clears every
prescription. A change made between routing steps ends the sync batch
at the end of the step it was made in, so it applies over exactly that
step even when the batch would otherwise span several steps (a
`COUPLING_SYNC` span, or a variable routing step running shorter than
the nominal one); one-shot prescriptions then expire on the step after.
Any change also marks the forcing state dirty, bypassing the 30 s
refresh cadence.

Implementation: the exchange law and its sensitivity are
@ref openswmm::twoD::computeNodeCouplingQ and
@ref openswmm::twoD::computeNodeCouplingDQdh1d
(`src/engine/2d/coupling/NodeCoupling.cpp`, which also holds the
file-local `orificePhi`, `effectiveArea`, `wetVertexEta` and
`scatterCouplingFlux` helpers); outfall accumulation and tailwater caching are
`OutfallExchange` and
@ref openswmm::twoD::updateOutfallBoundaries; the in-marcher exchange
loop is the tier-0 tail of
`openswmm::twoD::ExplicitInertialSolver::fireCells`; the batch
orchestration and booking are
@ref openswmm::twoD::SurfaceRouter2D::advancePostRouting,
`openswmm::twoD::SurfaceRouter2D::coAdvanceStep` and
`openswmm::twoD::SurfaceRouter2D::accumulateMassBalance`; the
forcing entry points are declared in
`include/openswmm/engine/openswmm_2d.h`.

### 9.7.6 Where the spill is booked (`COUPLING_IN_FLOODING`)

The 1D routing continuity table of the status report carries a
**2D Coupling Outflow** row for the water that leaves a coupled junction
onto the mesh, separate from **Flooding Loss**. That split is the
accurate reporting: a coupling transfer is not flooding — the water is
still in the model, on the surface, and returns through the drains and
the coupled outfalls. `COUPLING_IN_FLOODING YES` books the spill into the
Flooding Loss row instead, and exists for one reason: comparing a run
against a build from before the split, where the spill sat inside
Flooding Loss.

The key changes the report only. The spill is an outflow of the 1D
system under either grouping, so the routing continuity error is
identical; every routed volume is identical; and the per-step flooding
rate that drives the flood reporting and the node flooding statistics
keeps the spill in both cases, since those statistics are about water
leaving the node upward, which a spill is whatever row the continuity
table puts it in. The 2D → 1D drain is external inflow under either
setting.

<!-- figure spec: the 1D routing continuity table under COUPLING_IN_FLOODING NO (spill in the "2D Coupling Outflow" row) and YES (spill inside "Flooding Loss"), the same totals and the same continuity error in both; the 2D block of §9.9 unchanged beneath -->
![Figure 9-8](figures/png/hydraulics_ch9_coupling_modes.png)

*Figure 9-8 Where a node spill is booked under COUPLING_IN_FLOODING: the same totals and the same continuity error, in two different rows*

<!-- source: src/engine/2d/input/SectionHandlers2D.cpp:247-253; src/engine/2d/data/SolverOptions2D.hpp:420-429; src/engine/core/SWMMEngine.cpp:4975-4992 -->

## 9.8 Rainfall and evaporation on the mesh

Rainfall reaches the mesh from the project's rain gages, mapped by
`RAINFALL_MODE`: `NATURAL_NEIGHBOUR` (the default) interpolates the
located gages onto every cell centroid with natural-neighbour (Laplace)
weights inside the gages' convex hull and inverse-distance weights
outside it; `NEAREST_NEIGHBOUR` gives every cell the reading of its
closest located gage; `SYSTEM` applies the arithmetic mean of all gages uniformly
and is the automatic fallback when no gage has a map location; `NONE`
applies no rain to the mesh. The interpolation — its weights, its
Delaunay construction, its degenerate cases and the way the weights are
built once and applied each step — is hydrology, and
@ref hydrology_ref_ch8_mesh_surface "Hydrology Chapter 8" gives it.
**`NONE` is not an optimization, it is a modelling decision.** If the
project's subcatchments already convert the storm to runoff and deliver
it to nodes, rain on the mesh double-counts the same storm. Use `NONE`
whenever the surface is meant to receive only what the network gives it.

Evaporation on the mesh is governed by `EVAPORATION`:

- **`YES`** (the default) makes evaporation a forcing-only sink: the
  demand rate is zero unless the C API prescribes one per cell or
  uniformly (`swmm_2d_force_evap`, §9.7.5). The project's `[EVAPORATION]`
  section does not reach the mesh.
- **`CLIMATE`** takes the project's climate evaporation rate — the
  same rate the subcatchments see, converted to m/s — as the demand on
  every cell not carrying a forcing override; an override replaces or
  adds to it per cell as the forcing API directs.
- **`NO`** holds the sink at zero and ignores forcing.

Whatever supplies the demand, the sink actually applied is the demand
tapered by the cubic Hermite ramp (9-26) below `DRY_DEPTH`, with
\f$e_{eff} = 0\f$ for a dry cell or a negative demand: a drying cell cannot
evaporate more water than it holds, and negative demand is not a
condensation source. The taper is applied in the same form at every
point the sink enters — the lazy pass over inactive cells and the cell
firing of §9.5.8 — and evaporation is taken first, with infiltration
applied against what is left, so a surface-only project is bitwise
unchanged by the infiltration machinery; both sinks feed a volume update
floored at zero, so the pair cannot leave a cell with negative water.

Infiltration on the mesh — the per-cell methods, the destination of the
infiltrated water (lost, the subcatchment aquifer, or the mesh aquifer)
and its own step — is hydrology and is documented in
@ref hydrology_ref_ch8_mesh_surface "Hydrology Chapter 8"; the mesh
aquifer it can feed is @ref hydrology_ref_ch9_mesh_groundwater
"Hydrology Chapter 9". With `INFILTRATION NO`, or no infiltration rows,
water on the surface leaves only by flowing away, evaporating, or
entering the network.

<!-- source: src/engine/2d/input/SectionHandlers2D.cpp:155-163,347-354; src/engine/2d/data/SolverOptions2D.hpp:143-165,306; src/engine/2d/SurfaceRouter2D.cpp:1376-1400; src/engine/2d/solver/SurfaceFluxCalculator.hpp:66-108; src/engine/2d/solver/ExplicitInertialSolver.cpp:511-516,563-566,1343-1346 -->

## 9.9 Reporting

The 2D domain carries its own mass balance, printed as a separate block
of the status report because its sign conventions are opposite to the 1D
routing balance:

```
  2D Surface Routing Continuity   cubic meters      10^6 ltr
  Initial Stored Volume ....
  Rainfall Inflow ..........
  1D -> 2D Spill Inflow ....
  Outfall Inflow ...........
  Boundary Inflow ..........
  2D -> 1D Drain Outflow ...
  Outfall Withdrawal .......
  Boundary Outflow .........
  Evaporation Loss .........
  Final Stored Volume ......
  Continuity Error (%) .....
```

Volumes are SI. Every term is booked from the volume actually applied —
after every cap, clamp and rescale — so the balance reflects the
volumes the solver actually applied. A mesh that infiltrates, or that
carries an aquifer, gains the rows those processes book; they are
described with the processes in @ref hydrology_ref_ch8_mesh_surface
"Hydrology Chapter 8" and @ref hydrology_ref_ch9_mesh_groundwater
"Hydrology Chapter 9". Where the spill appears in the *1D* table is the
subject of §9.7.6.

A **2D Solver Statistics** block reports cumulative substeps,
face-kernel evaluations, mean and last internal step, the minimum, mean
and maximum active-cell fraction over the rebuild samples, and the
occupancy share of each local-time-stepping tier. Those last two are the
diagnostic for the two performance mechanisms of §9.5.6 and §9.5.7: a
mesh with 100 % active cells is telling you the active set is not
helping, and a tier histogram concentrated in tier 0 is telling you the
same about local time stepping. A run under `[2D_OPTIONS] AMR DYNAMIC`
adds the adapts that changed the run mesh, the families joined and leaves
split, the coarsening marks the tree's closure refused, and the fewest and
most run cells; its substep counters sum over the marchers the adapts
replaced. A run with a `TURBULENCE_MODEL` adds the accepted mixing sub-steps
and the retries that halved one (§9.2.4). Two sub-steps per time step are the
least: more means that the diffusion limit divided a half or that the wave
limit made the solver repeat one. (`ORDER2_TIME_SCHEME RK2` counts one time
step as two internal steps, and after a restart from a checkpoint the mixing
counts cover only the resumed part.)

Per-cell results — depth, free-surface elevation, velocity, gradients,
maximum-depth and maximum-velocity envelopes, cumulative volume and a
per-cell continuity residual — are refreshed on a report-scale cadence
rather than every routing step, because the six full-mesh passes cost
several times the solver's own advance on a large mesh, and nothing
consumes them faster than the reporting interval. Coupling and outfall
heads read the solver's live state directly, never these derived fields.
`REPORT_2D NO` skips the derived-gradient refresh; it does not suppress
the results file. The reported gradients are Green–Gauss gradients of
the free surface limited by the Jawahar–Kamath (2000) limiter, whose
regularization is `LIMITER_EPSILON`; the limiter affects the output
fields only and enters no solver update.

`FULL_SWE` cell velocities come from the accepted conserved cell momentum,
including the initial snapshot and runs with all optional momentum processes
disabled. Local-inertial and diffusive-wave cell velocities are output-only
area-weighted least-squares fits to wet edge-normal velocities. For edge
volume flux Q and hydraulic cross-sectional area A, the fit minimizes
`sum A (n dot u - Q/A)^2`. A uses the selected MEAN/VFR face depth, edge length
and interior transmissivity; stage boundaries use their own closure depths.
Accumulating `sum A n n^T` and `sum n Q` avoids division by tiny edge sections
and by the whole-cell mean depth. There is no diagnostic discharge clip or
speed cap. The fit is a representative vector and need not reproduce every
edge flux exactly; original edge fluxes remain the conserved hydraulic data.

Dry-cell vectors are zero. Wet-cell vectors are paired NaNs when wet edge
normals cannot determine two components (relative determinant tolerance
`1e-10 * trace^2`), input is nonfinite, or an accepted averaged flow has no
currently wet section. NaN means unavailable, not zero velocity. Velocity
maxima use finite samples only, retain NaN if none exist, and cannot bound
speeds during unavailable intervals. Depth and speed envelopes are sampled
independently; their peaks need not occur at the same time. Good water
continuity alone does not establish velocity accuracy.

Figure 9-9 applies the fit to a triangle and a quadrilateral, and shows the
case it refuses. Every edge of the triangle is wet at one depth, and one edge
carries 30 % more than a uniform (0.60, 0.25) m/s flow would: the fit returns
(0.70, 0.32) m/s and leaves a residual of −0.06 m/s on every edge. The same
excess on a 0.02 m edge of the quadrilateral moves the vector by less than
0.01 m/s, because that edge's weight is small. With two opposite edges wet and
the other two dry, the wet normals are parallel and the cell reports NaN.

![Figure 9-9 The least-squares cell velocity](figures/png/hydraulics_ch9_lsq_cell_velocity.png)

*Figure 9-9 The output cell velocity of the local-inertial and diffusive-wave closures: edge-normal velocities Q/A and the area-weighted least-squares vector on (a) a triangle and (b) a quadrilateral with one shallow edge, and (c) the rank-deficient case reported as NaN. Velocities in m/s, depths in m; synthetic edge data fitted with the engine's algorithm.*

The same refresh keeps whole-run statistics of each cell, written with the
envelopes: maximum and minimum free-surface elevation, the time-weighted mean
depth and mean velocity (integrals over the refresh spans divided by the time
they cover; an unavailable velocity adds nothing), the velocity at the
maximum speed, and the times of the maximum depth and the maximum speed in
hours from the start of the simulation. A cell without a sample of a kind is
NaN there: a time of maximum depth exists only once the cell has held water.
Each dataset names its statistic in `cell_methods` (`time: maximum`,
`time: minimum`, `time: mean`). Checkpoints carry the statistics, so a resumed
run continues them; a checkpoint written before they existed restarts them at
the restore.

Figure 9-10 maps three of these statistics for the coupled worked example of
@ref application_manual_ch6_coupled_1d2d "Application Manual Chapter 6". In
six of its eight cells the depth and the speed peak at different times. The
four northern cells are fastest 0.5 minutes into the run and deepest at
8.2 minutes; the southern cells T0, T2 and T3 are deepest at 3.0 hours, when
the tidal stage on the east edge crests, and T0 and T3 are fastest at
8.2 minutes.

![Figure 9-10 Whole-run statistics of the coupled worked example](figures/png/hydraulics_ch9_whole_run_statistics.png)

*Figure 9-10 Whole-run statistics of the coupled worked example, read from its results file: (a) the maximum depth (m), (b) the time of the maximum depth and (c) the time of the maximum speed, in hours from the start of the run (minutes below one hour). Simulated: coupled_1d2d/2d_complete_example.inp, six hours.*

Saved rendering uses available stored velocity arrays as authoritative,
including their NaNs. Edge reconstruction is retained only for sources or
frames without a stored pair. The bulk C API `swmm_2d_get_velocities_bulk`
exposes the same physical Cartesian SI vectors and NaN convention. The GUI
streams all three closures' vectors before the matching depth packet,
including them in bounded history and sparse regional reads. Arrows and
particles omit unavailable vectors and never borrow a neighboring vector
into an unavailable cell. These output rules change no solver flux, momentum,
wetting threshold, depth or water balance.

Two distinct vertex reconstructions exist and must not be confused. The
**solver** field is the pseudo-Laplacian stencil of Kumar et al. (2009),
built once from cell-centre geometry with Lagrange multipliers enforcing
linear exactness; dry cells contribute their bed elevations, which the
solver relies on. The **rendering** field is a wet-masked, depth-weighted
mean of the incident wet cells' free surfaces, with a wetted-contact
gate so that a cell votes at a corner only where its water actually
reaches it. Interpolating the solver field for display would drag water
surfaces up dry banks and down into thin films; interpolating the
rendering field in the solver would break the active-set logic.

**The results file.** With `OUTPUT_FILE` set in `[2D_OPTIONS]`, results
are written to an HDF5 file following the CF-1.11 and UGRID-1.0
conventions for unstructured meshes — mesh topology (mixed topology for
a mesh with quads, §9.3.1), node and face coordinates, bed elevations
and roughness written once, then the selected time-varying fields
appended. The file opens directly in ParaView, QGIS, or any
CF/UGRID-aware reader. Four keys shape it:

- **`OUTPUT_PRECISION`** — `FLOAT32` (the default, halving the file at
  about seven significant digits) or `FLOAT64` for bit-for-bit parity
  tooling. Mesh geometry always stays float64: projected coordinates are
  of order \f$10^{6}\f$ m and single precision would lose centimetres
  there, whereas depth and velocity fields carry no such offset.
- **`OUTPUT_COMPRESSION`** — a deflate level 0–9 applied, with the
  byte-shuffle filter, to the chunked time-varying datasets; 0 writes
  them uncompressed.
- **`REPORT_2D_STEP`** — the cadence of the time-varying datasets, in
  `HH:MM:SS` or numeric seconds. Fractional values survive API queries
  and INP save/reopen; numeric seconds also apply to `INFIL_STEP`.
  It must be a positive
  multiple of `REPORT_STEP`; unset, the 2D file follows the report
  step.
- **`REPORT_2D_VARIABLES`** — which dataset groups are written. The
  value is a preset or a list of the tokens of Table 9-4; `DEPTH` is
  always included, since every reader keys the time axis on it, and a
  group not selected is not created in the file, so readers treat every
  time-varying dataset as optional. `DEFAULT` is everything a user
  renders or plots with the solver diagnostics off; `MINIMAL` is the
  depth map, the render reconstruction and the envelopes; `ALL` is every
  group; `NONE` is `DEPTH` alone.

| Token | Datasets | In `DEFAULT` |
|---|---|---|
| `DEPTH` | `Mesh2_face_depth`, `Mesh2_face_head` | always |
| `VELOCITY` | `Mesh2_face_vx`, `Mesh2_face_vy` | yes |
| `EDGE_FLUX` | `Mesh2_edge_flux` (GUI velocity reconstruction, profile flux) | yes |
| `NODE_HEAD` | `Mesh2_node_head`, `Mesh2_node_depth` (the rendering reconstruction) | yes |
| `SPECIES` | `Mesh2_face_species_conc`, when transport rows exist | yes |
| `RAINFALL` | `Mesh2_face_rainfall`, `Mesh2_face_rain_cum` | yes |
| `INFILTRATION` | `Mesh2_face_infil_rate`, `Mesh2_face_infil_cum` | yes |
| `COUPLING` | `Mesh2_face_coupling_flux`, `Mesh2_face_net_source` | no |
| `GRADIENTS` | `Mesh2_face_grad_hx`, `Mesh2_face_grad_hy` and their limited pair (solver diagnostics) | no |
| `CONTINUITY` | `Mesh2_face_continuity_err` (solver diagnostic) | no |
| `ENVELOPES` | `Mesh2_face_max_depth`, `Mesh2_face_max_velocity`, `Mesh2_face_max_continuity_err` (with `CONTINUITY`), `Mesh2_face_max_head`, `Mesh2_face_min_head`, `Mesh2_face_mean_depth`, `Mesh2_face_mean_vx`, `Mesh2_face_mean_vy`, `Mesh2_face_peak_vx`, `Mesh2_face_peak_vy`, `Mesh2_face_time_max_depth`, `Mesh2_face_time_max_velocity` (one value per face; see above) | yes |
| `BUILDUP` | `Mesh2_face_buildup`, when `[2D_COVERAGES]` rows resolved | yes |
| `GROUNDWATER` | the per-cell `Mesh2_face_gw_*` fields, the groundwater ledger and the node-exchange cumulative, when a mesh aquifer resolved | yes |
| `GW_DETAILED` | `Mesh2_face_gw_theta_sigma` per layer and face — \f$m\f$ layers × nFace per step | no |
| `HEAT` | Water, mesh bed, soil, and mesh-connected LID temperature/energy/capacity fields; fixed-grid soil layers; signed cumulative thermal receipts and residuals | no |

*Table 9-4 The fifteen `REPORT_2D_VARIABLES` tokens*

`HEAT` is opt-in and writes fields only when the corresponding thermal owner is initialized. Face fields use the `[time, face]` layout; soil-layer fields use `[time, layer, face]`, with the top layer first and a static center-depth field in metres. Mesh-connected LID physical cells are reported on a separate `[time, lid_layer]` axis. The static `Mesh2_lid_layer_*` mapping datasets identify each LID layer's network node, mesh face, physical cell, control, authored layer, elevation bounds, and area. A zero-capacity physical layer has zero energy and capacity and a NaN temperature; this is distinct from an unowned mesh face, which is NaN in face-based fields. `Mesh2_lid_layer_ground_contact_energy` is cumulative signed energy in joules, positive into that LID layer from its mesh-ground contact. It is the equal-and-opposite per-layer counterpart to `ground_heat_budget`'s `lid_contact_j` term. `mesh_heat_budget` and `ground_heat_budget` use `[time, face, term]`, units of joules, and carry named term/sign-convention attributes. Their receipts are cumulative from initialization; internal water/bed and water/channel contacts are signed and cancel in the combined owner balance. The groundwater budget residual is stored energy minus initial energy and the listed cumulative receipts.

When `BED_HEAT_MODEL LOCAL_STORAGE` is active, `HEAT` writes the local bed's initial and current sensible energy, heat capacity, temperature, and fixed porewater volume. With transported species it also writes porewater concentrations, initial species amounts, cumulative surface-to-bed species exchange, and generated bed age. Species dimensions follow each dataset's `species_names` and `species_units` attributes; the temperature row is excluded, age concentration is in hours, amount fields multiply the species units by m³, and exchange is positive from surface water into the bed. Initial energy and initial species amounts are constant since-initialization fields; cells without local bed porewater are NaN. These fields use the model's local finite-bed storage; they do not include groundwater-owned channel contacts. The thermal result schema version is 6. `HEAT` is excluded from `DEFAULT` to preserve existing results-file contents; add it explicitly or select `ALL` to write it.

**`REPORT_2D_SPECIES`** narrows the `SPECIES` group to a list of species
names (`ALL`, the default, writes every transported species). The
species themselves — pollutants, MSX species, water age and temperature
on the mesh — are the subject of @ref quality_ref_ch10_mesh_quality
"Quality Chapter 10"; the groundwater datasets and the aquifer block of
the status report are described in @ref hydrology_ref_ch9_mesh_groundwater
"Hydrology Chapter 9".

**Sealed lids.** When a 2D-coupled node has a sealed lid
(§9.7.1, *Sealed lids and blowouts*), the status report adds a **Coupled Node
Blowout Summary**: per node its SurDepth, the number of blowouts, the elapsed
time of the first, the hours spent blown out and the lid state at the end of
the run. The results file then carries `coupling_node_lid_state`, an int8
`[time, node]` series of the state codes (1 sealed, 2 blown out)
whose `node_names` attribute lists the lid nodes in column order. It is
written whatever `REPORT_2D_VARIABLES` selects and is absent from a model
without sealed lids.

**Subsecond report steps.** For subsecond reports, use an explicit clock such as
`REPORT_STEP 0:00:00.1`. Fractional clock seconds are preserved for
`REPORT_STEP`, `WET_STEP` and `DRY_STEP`, including save/reopen. Bare numeric
values for these options retain legacy decimal-hour semantics; for example,
`REPORT_STEP 0.1` means six minutes. `ROUTING_STEP` retains its numeric-second
convention. The Test 6 sensitivity runner verifies the actual native HDF5
report grid before starting the long cases.

<!-- source: src/engine/2d/data/Report2DVars.hpp:28-36,63-88; src/engine/2d/data/SolverOptions2D.hpp:167-206,255-270; src/engine/2d/input/SectionHandlers2D.cpp:164-170,273-310; src/engine/2d/output/Default2DOutputPlugin.cpp:58-65,229-256; src/engine/2d/SurfaceRouter2D.cpp:48-52; docs/manuals/reference/hydraulics/sections/Chapter9-TwoDimensional.md:1220-1278 (retained text) -->

## 9.10 Verification against analytic solutions

The solver is verified against the SWASHES compilation of analytic
shallow-water solutions (Delestre et al., 2013), with the reference
formulas implemented independently of the engine. The figures below are
the relative \f$L^1\f$ depth error and the mass-balance error over the run;
steady cases are graded on the time mean of the final half of the
simulation.

| Case | SWASHES § | rel. \f$L^1\f$ depth error | mass error | graded against |
|---|---|---|---|---|
| Lake at rest, immersed bump | 3.1.1 | \f$6.3\times10^{-11}\f$ | \f$-7\times10^{-14}\f$ % | analytic |
| Lake at rest, emerged bump | 3.1.2 | \f$1.4\times10^{-16}\f$ | 0 | analytic |
| Subcritical flow over a bump | 3.1.3 | 0.67 % | \f$-6\times10^{-13}\f$ % | analytic |
| MacDonald 1000 m, subcritical | 3.2.1 | 2.0 % | \f$2\times10^{-11}\f$ % | analytic |
| Transcritical, no shock | 3.1.4 | 27 % | \f$-7\times10^{-13}\f$ % | baseline |
| Transcritical with shock | 3.1.5 | 12 % | \f$-8\times10^{-13}\f$ % | baseline |
| Stoker wet-bed dam break | — | 6.2 % | \f$-1\times10^{-12}\f$ % | baseline |
| Ritter dry-bed dam break | — | 10 % | \f$-3\times10^{-12}\f$ % | baseline |
| Thacker planar, 1D | — | 78 % | \f$7\times10^{-13}\f$ % | baseline |
| Thacker radial, 2D | — | 29 % | \f$-7\times10^{-14}\f$ % | baseline |
| Thacker planar, 2D | — | 43 % | \f$7\times10^{-14}\f$ % | baseline |
| MacDonald 1000 m, supercritical | 3.2.1 | 19 % | \f$-2\times10^{-13}\f$ % | expected failure |

Four observations follow.

**Well-balancedness is exact.** Both lake-at-rest cases sit at rounding,
including the emerged bump, which is a wetting and drying problem. The
C-property of §9.5.3 holds exactly.

**Mass conservation is exact.** Every case closes to \f$10^{-11}\f$ % or
better, which is round-off for the volumes involved. This is the
structural guarantee of (9-13) and (9-14), and it holds through wetting,
drying, positivity rescaling and boundary clamping.

**Accuracy is good where the approximation holds and degrades where it
does not.** The subcritical bump and the subcritical MacDonald channel
meet analytic tolerances. The transcritical, dam-break and oscillating
cases are graded against recorded baselines instead, because the
missing convective term is a physics limit rather than a discretization
error that a finer mesh would remove.

**The failure mode is specific and worth recognizing.** On the
subcritical bump, the computed free surface is dead flat over the crest,
where the analytic solution dips. That is not a defect: a flat \f$\eta\f$ is
the *exact* frictionless steady state of (9-2), because the dip is
\f$\Delta(v^{2}/2g)\f$ and there is no \f$q^{2}/h\f$ term to produce it. The
residual 0.7 % error is that dip and nothing else. The supercritical
MacDonald channel is recorded as an expected failure for the same
reason, one order more severely: with no convective inertia the fully
supercritical profile never steadies at all, and develops a roll-wave-like
unsteadiness. If your problem looks like that case, this is not the
solver for it.

### 9.10.1 Qualification of the revised reconstruction and CPU implementation

The October 2026 review separated numerical corrections from
arithmetic-preserving CPU optimization. The corrected implementation
uses connected wet stencils, a conditioned shoreline fit, a positive
face-depth polynomial and a consistent within-cell bed force. Resting
lakes alone cannot expose all defects: a method may preserve a constant
surface but still give the wrong mass flux or bed force for a sloping
surface. The focused tests therefore also check linear wet-face mass
flux, cell-to-face pressure integration, bounded thin-depth forces,
phase/depth/velocity in planar Thacker oscillations, and distorted
triangular, quadrilateral and mixed shorelines.

The final qualification rebuilt the retained CPU solver and passed 169
of 170 tests across 15 suites; one unavailable Kokkos OpenMP plugin test
was skipped. Twelve fresh paired full-engine runs matched API states,
water accounting, normalized reports and all HDF5 contents exactly for
local-inertial rain/infiltration/drain/pipe workloads with zero, eight
and 32 transported species. The preceding optimization qualification
also has 70 exact analytical pairs and 12 exact coupled pairs, including
FULL_SWE, FLAT/VFR storage and a wet Bellinge interval. Those results
were carried forward after verifying source and evidence hashes, rather
than counted as newly executed tests.

For depth accuracy against mesh size, the reference is the phase-7
reconstruction at 128 divisions and the final implementation at 96
divisions, over three Thacker periods, one CPU thread and second-order
reconstruction. The final mesh has 43.75% fewer cells. Both endpoint and
time-mean depth errors improve in all four cases:

| Bowl / mesh | Reference endpoint depth L1 | Final endpoint depth L1 |
|---|---:|---:|
| Radial / triangles | 3.88% | 2.97% |
| Radial / quadrilaterals | 7.29% | 4.90% |
| Planar / triangles | 7.84% | 6.30% |
| Planar / quadrilaterals | 10.70% | 9.51% |

The depth error is the area-weighted absolute depth error divided by the
area-weighted exact depth. A separate history run computes the arithmetic
mean of the sampled relative errors. All eight comparison runs keep
nonnegative depth, with maximum absolute relative volume error
\f$1.34\times10^{-14}\f$. The final implementation also took less
processor time in every paired run, as the smaller mesh leads one to
expect; this manual reports no timings. This is a depth-accuracy
comparison, not equal velocity error or a general convergence order.

The wet Bellinge control uses 25,600 loaded cells, a cold-start ten-minute
storm interval, VFR storage and second-order FULL_SWE. It advances 2,728
internal steps and 104,574,000 face evaluations, with 99.5% mean active
cells. Its exact before/after agreement validates the CPU optimization,
not catchment calibration or agreement with observed flooding. The
separately timed early Bellinge interval is dry and must not be used as
wet-storm performance evidence.

Long-period damping remains, especially on coarse meshes. Wet-front
velocity safeguards and the reported depth improvements do not constitute
an arbitrary-mesh stability proof. GPU execution was unavailable and is
not validated by CPU agreement. The engine manual's
@ref engine_manual_2d_cpu describes the implementation, benchmark controls
and reproduction prerequisites. Detailed source manifests, tests and
measurements are in `reviews/cpu_2d_2026_10_03/accuracy_phase9`,
`cpu_phase10`, `cpu_phase11` and `cpu_phase12` in the engine repository.
Full-engine review binaries use a consistent frozen supporting-engine
build and do not qualify unrelated concurrent 1D changes.

### 9.10.2 Convergence order with a moving shoreline

On the planar and radial Thacker basins, `FULL_SWE` with
`RECONSTRUCTION_ORDER 2` converges at about first order in the
\f$L^1\f$ depth error, not second. Expect this whenever the waterline
moves: shoreline cells keep their cell velocity and fit only the surface
(§9.5.10), and the limiter clips at the front. The table gives the
absolute \f$L^1\f$ depth error in m³, with the cell size halved from
0.1 m to 0.0125 m, under the default HANCOCK time stepping. The decks are
the SWASHES convergence decks of the benchmark repository.

| Basin, time | `DRY_DEPTH`, `H_MOVE` | 0.1 m | 0.05 m | 0.025 m | 0.0125 m | Orders |
|---|---|---:|---:|---:|---:|---|
| Planar, 4 s | 1e-4 m | 7.16e-3 | 3.05e-3 | 1.62e-3 | 1.23e-3 | 1.23, 0.91, 0.40 |
| Planar, 4 s | 1e-6 m | 7.17e-3 | 3.03e-3 | 1.36e-3 | 6.19e-4 | 1.24, 1.16, 1.13 |
| Radial, 6 s | 1e-4 m | 1.96e-2 | 9.10e-3 | 4.08e-3 | 2.47e-3 | 1.11, 1.16, 0.73 |
| Radial, 6 s | 1e-6 m | 1.92e-2 | 8.66e-3 | 3.63e-3 | 1.40e-3 | 1.14, 1.25, 1.37 |

`DRY_DEPTH` sets a floor of its own. Water at or below it carries no
momentum, which puts the basin out of phase by an amount that does not
shrink with the mesh: about 3 ms on the planar basin at 1e-4 m. The error
then stops falling on fine meshes, and the order between the two finest
planar meshes drops to 0.4. At 1e-6 m the phase error shrinks with the
mesh and the order stays between 1.1 and 1.4; 1e-8 m gives the same
errors as 1e-6 m. A convergence study of these basins should therefore
set `DRY_DEPTH` and `H_MOVE` to 1e-6 m or less. The default `DRY_DEPTH`
of 1 mm (§9.5.9) has the same effect, more strongly.

### 9.10.3 Wind setup in a closed basin

The wind source of §9.2.5 is checked against the exact rest state of a
closed, flat basin (benchmark
`tests/benchmarks/manufactured/2d-wind-setup-closed-basin`, whose scripts
write the deck and read the result). The basin is 10 km by 1 km, 2.00 m
deep, meshed as 250 m squares split into 320 triangles, with walls on
every side and a steady westerly of 10 or 20 m/s for three days. At rest
the momentum equation reduces to \f$g\,H\,dH/dx = k\f$ with
\f$H = h_0 + \eta\f$, so

| | | | |
|---|---|---|---|
| \f[H^{2} = C + \frac{2\,k\,x}{g}\f] | Closed-basin setup | (9-52) | |

with \f$C\f$ fixed by the volume (mean \f$\eta = 0\f$). Friction plays no
part at rest. The setup reported is the head difference between the two
end columns of cells, averaged over the last 12 h; their centroids sit at
\f$x\f$ = 125 m and 9875 m, so the exact value is taken between those two
points (0.0862 m and 0.5016 m), not wall to wall (0.0884 m and
0.5147 m). The runs start on the exact profile, so the speed left at the
end is the scheme's own imbalance rather than the 75-minute seiche that a
start from rest rings up.

| Closure | Order | Wind | Setup, model / exact | Max head error | Residual speed, max / mean |
|---|---|---|---|---|---|
| `FULL_SWE` | 1 | 10 m/s | 0.0862 / 0.0862 m | \f$4.9\times10^{-5}\f$ m | 1.9 / 1.9 mm/s |
| `FULL_SWE` | 1 | 20 m/s | 0.5014 / 0.5016 m | \f$4.2\times10^{-4}\f$ m | 13 / 11 mm/s |
| `FULL_SWE` | 2 | 10 m/s | 0.0861 / 0.0862 m | \f$4.6\times10^{-5}\f$ m | 1.7 / 0.06 mm/s |
| `FULL_SWE` | 2 | 20 m/s | 0.5013 / 0.5016 m | \f$3.1\times10^{-4}\f$ m | 12 / 0.43 mm/s |
| `LOCAL_INERTIAL` | 1 | 10 m/s | 0.0861 / 0.0862 m | \f$1.4\times10^{-5}\f$ m | 0.007 / 0.003 mm/s |
| `LOCAL_INERTIAL` | 1 | 20 m/s | 0.5007 / 0.5016 m | \f$5.4\times10^{-4}\f$ m | 0.22 / 0.08 mm/s |

*Table 9-8 Closed-basin wind setup against (9-52)*

Every run matches the exact setup within 0.2 %, with no cross-wind tilt.
The residual speeds differ by closure:

- **`LOCAL_INERTIAL` is at rest**, as §9.5.3 predicts for the
  chord-projected source.
- **First-order `FULL_SWE` keeps a steady downwind current**, uniform over
  the basin and carrying no net water. The first-order HLLC mass flux holds
  a diffusion term proportional to the depth step between cells; on a
  tilted surface it moves water upwind, and the steady state answers with
  a downwind velocity that cancels it. Its size is about
  \f$\tfrac{1}{2}\sqrt{g h_0}\,\Delta\eta/h_0\f$ for a head step
  \f$\Delta\eta\f$ per cell, so it shrinks with the cell size. The heads
  are unaffected.
- **Second-order `FULL_SWE` removes most of it.** The remaining speed is
  confined to the cells against the two end walls, where the
  reconstruction falls back to first order.

Started from rest instead, the setups and head errors agree with the
table within 0.4 mm, but the first seiche of the basin (period
\f$2L/\sqrt{g h_0}\f$ = 75 min) still swings ±2 to 4 mm/s at the centre
after three days under `LOCAL_INERTIAL` and second-order `FULL_SWE`:
Manning friction damps it only slowly at those speeds.

## 9.11 Options

All keys live in `[2D_OPTIONS]`. This section is an index, not a
reference: the theory each key selects or tunes is in the section named
beside it, and the accepted values and defaults are documented once, in
the engine manual (@ref engine_manual_sect_2D_OPTIONS), so that a
default changed there is not contradicted here. The 2D grammar as a
whole is @ref engine_manual_ch2_input_file, with the boundary and mesh
sections at @ref engine_manual_sect_2D_BOUNDARY_CONDITIONS,
@ref engine_manual_sect_2D_QUADS and @ref engine_manual_sect_2D_MESH_FILE.

| Key | Theory section |
|---|---|
| `MAX_TIMESTEP` | §9.5.5; also caps the co-advance span of §9.7.3 |
| `DRY_DEPTH` | §9.5.9, Table 9-1 |
| `COUPLING_CD` | §9.7.1, §9.7.5 |
| `COUPLING_SYNC` | §9.7.3 |
| `LIMITER_EPSILON` | §9.9 |
| `FLUX_DH_EPS` | §9.5.11, §9.6 |
| `RAINFALL_MODE` | §9.8; @ref hydrology_ref_ch8_mesh_surface |
| `REPORT_2D` | §9.9 |
| `CELL_CLOSURE` | §9.4, §9.4.2 |
| `FACE_RECONSTRUCTION` | §9.5.2 |
| `VFR_MIN_WET_FRAC` | §9.4.1 |
| `OUTPUT_FILE` | §9.9 |
| `INTEGRATOR` | §9.5; `EXPLICIT` is the only value, the others are retired (below) |
| `MOMENTUM_EQUATION` | §9.2, Table 9-2 |
| `RECONSTRUCTION_ORDER` | §9.5.10, §9.5.6 |
| `FRONT_REBUILD` | §9.5.7 |
| `THETA` | §9.5.1 |
| `THETA_REFERENCE_STEP` | §9.5.1; zero keeps the per-firing weight, positive seconds define physical-time retention |
| `CFL_NUMBER` | §9.5.5; clamped to ½ under `FULL_SWE`, §9.5.10; the diffusion safety fraction of §9.5.11 |
| `H_MOVE` | §9.5.7 |
| `LTS_TIERS` | §9.5.6 |
| `FROUDE_MAX` | §9.5.1 |
| `ADVECTION` | deprecated spelling of the convective term — §9.2.3, Table 9-2, and the retired keys below |
| `COUPLING_AREA` | §9.7.5 |
| `COUPLING_IN_FLOODING` | §9.7.6 |
| `BACKEND` | §9.11.1 |
| `OUTPUT_PRECISION` | §9.9 |
| `OUTPUT_COMPRESSION` | §9.9 |
| `REPORT_2D_VARIABLES` | §9.9, Table 9-4 |
| `REPORT_2D_SPECIES` | §9.9; @ref quality_ref_ch10_mesh_quality |
| `REPORT_2D_STEP` | §9.9 |
| `INFILTRATION` | @ref hydrology_ref_ch8_mesh_surface |
| `INFIL_STEP` | @ref hydrology_ref_ch8_mesh_surface |
| `INFIL_DEFAULT_METHOD` | @ref hydrology_ref_ch8_mesh_surface |
| `INFIL_DESTINATION` | @ref hydrology_ref_ch8_mesh_surface; cells under a `[2D_AQUIFER]` take no destination, the aquifer computing their intake (@ref hydrology_ref_ch9_mesh_groundwater) |
| `EVAPORATION` | §9.8 |
| `TRANSPORT_POLLUTANTS` | @ref quality_ref_ch10_mesh_quality |
| `TRANSPORT_MSX` | @ref quality_ref_ch10_mesh_quality |
| `TRANSPORT_AGE` | @ref quality_ref_ch10_mesh_quality |
| `TRANSPORT_TEMPERATURE` | @ref quality_ref_ch10_mesh_quality |
| `GROUNDWATER` | @ref hydrology_ref_ch9_mesh_groundwater |
| `GW_ET` | @ref hydrology_ref_ch9_mesh_groundwater |
| `DISPERSION` | @ref quality_ref_ch10_mesh_quality |
| `WIND_STRESS` | §9.2.5, Table 9-7 |
| `WIND_SPEED_SERIES` | §9.2.5, (9-47), (9-50) |
| `WIND_DIRECTION_SERIES` | §9.2.5, (9-50) |
| `WIND_SPEED_UNITS` | §9.2.5, (9-50) |
| `WIND_DRAG` | §9.2.5, (9-48) |
| `WIND_CD` | §9.2.5 |
| `WIND_CD_MAX` | §9.2.5, (9-48) |
| `WIND_MIN_DEPTH` | §9.2.5, (9-49) |
| `WIND_AIR_DENSITY` | §9.2.5, (9-47) |
| `WIND_WATER_DENSITY` | §9.2.5, (9-46) |

*Table 9-5 The fifty-two live `[2D_OPTIONS]` keys and the theory each
selects*

### 9.11.1 The computational backend {#hydraulics_ref_ch9_backend}

The computational backend is chosen by `BACKEND`. The built-in `CPU`
marcher is OpenMP-threaded on the host and uses the project's `THREADS`
setting; `OMP`, `CUDA`, `HIP` and `SYCL` name a Kokkos plugin and load it
outright (a plugin that is not installed, or reports no usable device,
falls back to `CPU` with a notice — never a hard failure). `AUTO`, the
default, prefers a device plugin when one is installed and the mesh is
above the device floor (`OPENSWMM_2D_MIN_PARALLEL_CELLS_DEVICE`, default
10 000 cells), else `CPU`; it selects the OpenMP plugin only from the
cell count `OPENSWMM_2D_MIN_PARALLEL_CELLS` names, which has no default.
The `OPENSWMM_2D_BACKEND` environment variable overrides the option when
set (the same precedence `OPENSWMM_FV_BACKEND` has over `FV_BACKEND`).
`AUTO` leaves the OpenMP plugin alone because it has measured slower than
the built-in marcher at every size tried — an order of magnitude on a
25 000-cell coupled model, and 1.4–1.9× at 80 000, 320 000 and
1 280 000 cells on synthetic first-order meshes at 8 threads — since the
plugin pays a launch cost on every substep while the built-in path is
already threaded; `BACKEND OMP` still loads it. Whether a discrete GPU pays off is
likewise problem-dependent (§9.7.3: every routing step is a host↔device
round trip, and the junction-exchange and boundary passes run serially),
so a model that measures slower on `AUTO` should pin `BACKEND CPU`.

On a machine with more than one GPU the device plugins run on the first
unless the process asks for another. The environment variable
`OPENSWMM_GPU_DEVICE`, or `swmm_gpu_set_device` in the API, names a device
by its index, as `openswmm --list-devices` numbers them. It applies to
`CUDA`, `HIP` and `SYCL`, for the 2D marcher and the 1D finite-volume
network alike; the OpenMP plugin has one device and ignores it. The plugin
checks the device before Kokkos starts: a device it cannot run on (no such
index, or a CUDA card it has no device code for) makes the backend
unusable, so a named backend falls back to `CPU` with a notice and `AUTO`
moves on. Kokkos starts once per process on one device, so a choice made
after a run has started a device backend takes effect after the process
restarts; until then each run says which device it used. The choice
belongs to the machine and is never saved in the model.

The plugins implement the local-inertial, diffusive-wave and full
shallow-water schemes, the last at first and second order, on triangle,
quad and mixed meshes, with or without transport rows. On
the OpenMP plugin all three reproduce the CPU marcher's depths, heads,
face fluxes and (under `FULL_SWE`) cell velocities bit for bit; a device
backend agrees to its platform's rounding. Under `FULL_SWE` the front
rebuild's tier pull-down (§9.5.7) is an edge-ordered sweep, so the
plugin runs it on the host at each rebuild. The optional momentum
physics (Coriolis, eddy-viscosity mixing, wall drag) runs on the plugin
as well: the face stresses are gathered per cell in face order, the few
corner cells that borrow a neighbor's gradient stencil are processed in
order on one thread, and the kinetic-energy total that accepts or rejects
a mixing sub-step is summed in blocks of 64 cells on the device and over the
blocks on the host. The CPU marcher sums the same blocks in the same order, so
each decision matches.

Transport rows (pollutants, reaction species, water age and a passive
temperature row) ride the same kernels. Each face books its advective and
dispersive transfers into its own two accumulator slots, each cell gathers
its faces in the CPU marcher's order, and boundary edges and junction
exchange points carry the rows inside the runs and groups that already
keep their water in serial order. On the OpenMP plugin the cell masses,
the runoff volumes and the per-point drained mass match the CPU marcher
bit for bit under every closure. Run totals (the mass ledgers) are summed
on the host from one slot per cell, boundary edge or exchange point, so
they do not depend on the thread count; they agree with the CPU marcher's
to rounding, because the CPU marcher adds per-thread subtotals.

The stage that follows each advance also runs in the plugin: water
aging, first-order pollutant decay and, for a reaction system of `RATE`
and `FORMULA` species under `SOLVER EUL` or `RK5`, the reactions
themselves, one wet cell per kernel thread. The host integrator and the
plugin run the same kernel source, and the decayed mass is summed on the
host in cell order, so the result matches the host stage bit for bit on
OpenMP. A system with an `EQUIL` species, an implicit solver (`ROS2`,
`BDF2`) or more than 16 species or 48 terms keeps its reactions on the
host, on the masses the plugin copies back; the run log says which side
runs them. A cell whose reaction step fails keeps its state and is
reported, as on the host, except that the plugin does not integrate dry
cells and so never reports one. Buildup and washoff run on the host.

A model that exchanges heat between the surface water and the atmosphere
or the bed (`HEAT_MODEL COUPLED`) is
refused by the plugin loudly — under `AUTO` as well, since a model that
silently lost its plugin would look like a performance regression — and
served by the CPU marcher. There is no silent physics substitution. The
same holds for `FRONT_REBUILD YES` outside `FULL_SWE`, coupled
groundwater and porous heat. The run notice names each missing capability, and such a
model loads no plugin at all.

Figure 9-12 traces the choice for both solvers: the 1D finite-volume network
of @ref hydraulics_ref_ch8_device_backend "Section 8.9.1" and the 2D marcher of
this section. They differ in what `AUTO` means, since the 1D solver stays on
the CPU under `AUTO` while the 2D marcher applies the mesh-size floors, and in
when the scope is checked: the 2D marcher checks the model before it loads a
plugin, the 1D solver after loading one and again at every advance.

<!-- workflow: compute_backend -->
<pre class="mermaid">
flowchart TD
    A[Run opens the option - FV_BACKEND for the 1D finite-volume network, BACKEND in 2D_OPTIONS for the mesh, default AUTO] --> B{OPENSWMM_FV_BACKEND or OPENSWMM_2D_BACKEND set}
    B -- yes --> C[The environment value replaces the option]
    B -- no --> D[The option value]
    C --> E{Which solver}
    D --> E
    E -- 1D finite volume --> F{Backend}
    F -- CPU or AUTO --> F0[CPU finite-volume solver - AUTO never loads a plugin]
    F -- OMP, CUDA, HIP or SYCL --> F1{Plugin installed, built for this engine, device present}
    F1 -- no --> F2[CPU solver, console notice gives the reason]
    F1 -- yes --> F3{Every option within the plugin scope}
    F3 -- no --> F4[CPU solver, report warning names the option]
    F3 -- yes --> F5[Device substeps - FV_LTS and FV_COMPACTION off, FV_STRUCTURE_COUPLING SUBSTEP clamped to ROUTING_STEP]
    F5 --> F6{This advance needs a CPU-only path}
    F6 -- yes --> F7[That advance runs the CPU loop, console notice once]
    F6 -- no --> F8[The advance runs on the device]
    E -- 2D mesh --> G{Backend}
    G -- CPU --> G0[Built-in CPU marcher]
    G -- AUTO, OMP, CUDA, HIP or SYCL --> G1{Model within the plugin capabilities}
    G1 -- no, for example HEAT_MODEL COUPLED or a mesh aquifer --> G2[CPU marcher, notice names each missing capability, no plugin loaded]
    G1 -- yes --> G3{AUTO}
    G3 -- no, a named backend --> G4{That plugin installed with a usable device}
    G4 -- yes --> GP[Plugin marcher]
    G4 -- no --> G5[CPU marcher with a fallback notice]
    G3 -- yes --> G6{At least 10000 cells and a CUDA, HIP or SYCL plugin with a device}
    G6 -- yes --> GP
    G6 -- no --> G7{OPENSWMM_2D_MIN_PARALLEL_CELLS set, at least that many cells and the OpenMP plugin}
    G7 -- yes --> GP
    G7 -- no --> G8[CPU marcher, notice gives the cell count and the device floor]
</pre>
<div class="workflow-links" data-workflow="compute_backend">
<span data-node="F3">@ref hydraulics_ref_ch8_device_backend "8.9.1 The device backend: what the plugin covers"</span>
<span data-node="F5">@ref hydraulics_ref_ch8_device_backend "8.9.1 The device backend: the global-step path"</span>
<span data-node="G1">@ref hydraulics_ref_ch9_backend "9.11.1 The computational backend: refused models"</span>
<span data-node="G6">@ref hydraulics_ref_ch9_backend "9.11.1 The computational backend: the AUTO floors"</span>
</div>

*Figure 9-12 How a run chooses the compute backend of the 1D finite-volume solver and of the 2D marcher, and where each falls back to the CPU (rendered diagram)*

<!-- source: src/engine/2d/solver/SurfaceSolverFactory.cpp:475-580 (makeSurfaceSolver: environment over option, capability refusal before any plugin, named backends, AUTO device floor 10000, OpenMP floor only from OPENSWMM_2D_MIN_PARALLEL_CELLS); src/engine/2d/solver/SurfaceCapabilities.hpp:31-84; src/engine/2d/SurfaceRouter2D.cpp:1338-1371; src/engine/hydraulics/fv/NetworkSolverFactory.cpp:433-470 (makeNetworkSolver: AUTO stays on the CPU); src/engine/hydraulics/Routing.cpp:1562-1596 (scope check after the plugin loads, structure clamp); src/engine/hydraulics/fv/ExplicitFvSolver.cpp:363-384 (deviceSupports), 583-584 (LTS and compaction off), 588-618 (per-advance fallback) -->

### 9.11.2 Retired keys

Keys retired with the earlier implicit integrator are accepted with a
warning and ignored on file load, so legacy models still open; on the
programmatic option-set path they are errors. Each row names where the
behaviour it once configured is now described.

| Key | Theory section |
|---|---|
| `MIN_TIMESTEP` | retired with the CVODE/ARKODE integrators — @ref hydraulics_ref_ch10_planned §10.9; the marcher's step is §9.5.5 |
| `REL_TOLERANCE` | retired with the CVODE/ARKODE integrators — @ref hydraulics_ref_ch10_planned §10.9 |
| `ABS_TOLERANCE` | retired with the CVODE/ARKODE integrators — @ref hydraulics_ref_ch10_planned §10.9 |
| `MAX_CVODE_STEPS` | retired with the CVODE/ARKODE integrators — @ref hydraulics_ref_ch10_planned §10.9 |
| `MAX_KRYLOV_DIM` | retired with the CVODE/ARKODE integrators — @ref hydraulics_ref_ch10_planned §10.9 |
| `LINEAR_SOLVER` | retired with the CVODE/ARKODE integrators — @ref hydraulics_ref_ch10_planned §10.9 |
| `PRECONDITIONER` | retired with the CVODE/ARKODE integrators — @ref hydraulics_ref_ch10_planned §10.9 |
| `JACOBIAN` | retired with the CVODE/ARKODE integrators — @ref hydraulics_ref_ch10_planned §10.9 |
| `ATOL_AREA_REF` | retired with the CVODE/ARKODE integrators — @ref hydraulics_ref_ch10_planned §10.9 |
| `COUPLING_INTERVAL` | superseded by the per-routing-step co-advance and `COUPLING_SYNC` — §9.7.3 |
| `COUPLING_WINDOW` | superseded by the per-routing-step co-advance and `COUPLING_SYNC` — §9.7.3 |
| `ACTIVE_SET` | the flux-active set is always on — §9.5.7 |
| `ACTIVE_SET_HALO` | the halo is the one-ring (five rings under `FRONT_REBUILD`) — §9.5.7 |
| `MOMENTUM` | superseded by `MOMENTUM_EQUATION` — §9.2; the IMEX blend it selected is @ref hydraulics_ref_ch10_planned §10.9 |
| `INTEGRATOR` other than `EXPLICIT` | the CVODE/ARKODE selections — @ref hydraulics_ref_ch10_planned §10.9 |
| `ADVECTION` | deprecated 2026-09-06 in favour of `MOMENTUM_EQUATION FULL_SWE` — §9.2.2, Table 9-2; still honoured with a warning so an old deck keeps its physics |

*Table 9-6 The sixteen retired `[2D_OPTIONS]` keys and values*

<!-- source: src/engine/2d/input/SectionHandlers2D.cpp:111-405 (every handler), 120-125 (DISPERSION), 175-182 (INTEGRATOR), 230-246 (ADVECTION), 393-405 (is2DRetiredOptionKey), 408-427 (is2DOptionKey); src/engine/2d/solver/SurfaceSolverFactory.cpp:280-310; plans/2D_INPUT_FORMAT_SPEC.md:65-123; docs/manuals/reference/hydraulics/sections/Chapter9-TwoDimensional.md:1363-1380 (retained backend text) -->

## 9.12 Limitations

- **No convective acceleration under the default closure.** (9-2) omits
  it. Persistently supercritical flow, drawdown over a crest, and
  momentum-dominated contractions fall outside the local-inertial
  model's validity rather than merely being under-resolved in it. §9.10
  quantifies this; `MOMENTUM_EQUATION FULL_SWE` (§9.2.2) restores the
  term, at the cost of a half-Courant step.
- **Infiltration on the mesh is a hydrology process, not a hydraulic
  one.** The face laws of this chapter know nothing of the soil; what
  leaves the surface downward, and where it goes, is set by the
  infiltration options of @ref hydrology_ref_ch8_mesh_surface
  "Hydrology Chapter 8". With infiltration off, water on the surface
  leaves by flowing away, evaporating, or entering the network, and
  losses to the ground must be represented through the subcatchments.
- **The Froude clamp is a numerical device** (local-inertial only). It
  bounds a velocity the momentum equation would otherwise leave
  unbounded. Results that sit on the clamp should not be regarded as
  physically meaningful.
- **Junction exchange is represented as an orifice.** The
  capped-pipe gate and its 5 cm transition band are a smooth
  approximation of grate hydraulics. Where inlet capacity governs, use the storm drain
  inlet models of §7.6 on the 1D side.
- **Geometry is planimetric.** Areas, lengths and normals are computed
  in plan (§9.3).
- **The mesh is never refined beyond its authored cells.** Under the
  default `AMR OFF` it is fixed and adaptivity is in time (§9.5.6).
  `[2D_OPTIONS] AMR DYNAMIC` coarsens it toward the base triangles of its
  `[2D_REFINEMENT]` tree where the water is flat and refines it back toward
  the authored mesh at the wet/dry front, so the authored cells are the
  finest the run uses (Engine Manual, Chapter 2). Mesh quality is the modeller's
  responsibility, and it is not a cosmetic one: cell size enters the
  stable step through (9-4), so a handful of tiny cells at a coupling
  point can set the substep for the entire mesh — and under
  `DIFFUSIVE_WAVE` the penalty is quadratic in the cell size (9-43).
- **A very rough block holds water back but is not a wall.** Under
  `FULL_SWE` a block of rough cells holds a thin sheet at the depth its
  friction slope balances (9-39a): rain at 60 mm/h on an 80 m plane at
  1 % with a block of \f$n = 10\f$ leaves the block 35 mm deep after
  30 min on 8 m cells and 40 mm on cells of 2 m and less, where
  `LOCAL_INERTIAL` and `DIFFUSIVE_WAVE` hold 36 mm and 40 mm and the
  scheme held 13 mm before. A face between a smooth and a rough cell
  resists with the depth-weighted mean of the two cells' friction rates,
  so at \f$n = 1000\f$ the block keeps the rain that fell on it and the
  plane above it ponds against its upstream edge; `DIFFUSIVE_WAVE` does
  the same. A patch that water can flow around (the same rain on a
  64 m square at 30 degrees to the grid, patch of \f$n = 10\f$) holds
  29 mm on 4 m and 2 m squares and 30 mm on the same squares split into
  triangles, where `LOCAL_INERTIAL` and `DIFFUSIVE_WAVE` hold 25 to
  29 mm and the scheme held 13 to 18 mm before. Draw a building as a
  hole in the mesh or as raised cells when water must not enter it at
  all.
- **`FACE_RECONSTRUCTION VFR_FACE` does nothing under `FULL_SWE`**
  (§9.5.2). A crest drawn as a line of high vertices needs
  `RECONSTRUCTION_ORDER 2` there, and still leaks next to a cell that
  falls back to first order.
- **Second-order feature limits.** `RECONSTRUCTION_ORDER 2` runs in
  global-step mode. Overland transport keeps it, with the rows carried
  upwind in space. Groundwater RK2 has a standalone CPU water-only profile;
  reactions/heat and borrowed owners remain guarded (§9.5.10). Long-period damping remains, and the
  shoreline fallback does not establish uniform second-order convergence
  on arbitrary meshes.
- **The Kokkos backends do not serve heat exchange or groundwater.**
  They run all three closures, the optional momentum physics and
  transport rows; surface heat exchange, coupled groundwater and porous
  heat run on the CPU marcher (§9.11.1).
- **Frozen 1D heads within a batch.** With `COUPLING_SYNC` > 0 the 1D
  heads a 2D advance sees are held for the batch. The error grows with
  the span.
- **Hot start files carry only part of the 2D state.** The EPA SWMM5
  format stores none of it. The native format stores the surface water
  (volumes, heads, depths, face fluxes, infiltration state and species
  masses, per authored cell under `AMR DYNAMIC`) and the 2D aquifer with
  its species; FULL_SWE momentum starts at rest (Engine Manual, Chapter 3,
  Hot Start Files). Neither stores bed or soil heat or queued
  surface–groundwater exchange. When coupled mesh/ground heat is
  active, the engine refuses hot start save and restore so a partial restart
  cannot silently discard that state.
- **Coupled thermal continuation uses an engine checkpoint.** The available
  engine-session route is `SWMMEngine::saveCheckpoint` and
  `SWMMEngine::loadCheckpoint`, with the same attached 2D common-source stage
  kept alive for the session. Restore is same-platform and requires a freshly
  initialized matching model and mesh/contact identity. The checkpoint profile
  accepts supported in-memory climate sources; active runtime forcing
  overrides and file-backed climate sources are refused. The input-file
  `SAVE HOTSTART` / `USE HOTSTART` commands do not create or restore this joint
  checkpoint. For the qualified attached 2D session, the engine checkpoint
  preserves shared 1D node/link temperatures and bed state together with the
  mesh soil columns and pending thermal receipts. Mapped open conduits using
  `MESH_CONTACTS` can therefore resume their channel-to-ground hyporheic heat
  exchange with the same mesh/contact identity. Restore is same-platform into
  a freshly initialized matching engine and attached mesh session. Direct
  hydraulic-component checkpoint files do not include thermal state.

- **Wind stress is uniform, depth-averaged and simple** (§9.2.5). From
  the `[2D_OPTIONS]` series one wind acts on the whole mesh: right for a
  bay or lake under synoptic weather, wrong for a hurricane, whose wind
  field varies over a few kilometres (a per-cell field can be supplied
  through `swmm_2d_force_wind_bulk`). The series must be a 10 m,
  neutral-stability, over-water wind; land and shoreline anemometers read
  low over open water and must be adjusted before use, and no sheltering
  or fetch limit is applied near shore. The stress accelerates the whole
  column, so the faster surface layer and the return flow at depth, and
  with them the surface drift of floating material, are not represented.
  Waves are absent: no wave setup, no radiation stress, no extra drag of
  young steep waves. The stress uses the absolute wind, not the wind
  relative to the moving water, the usual choice when currents are much
  slower than the wind. There is no atmospheric pressure gradient
  (inverse barometer), which storm surge needs. Other drag laws, such as
  Large and Pond (1981), are not offered; `WIND_DRAG CONSTANT` can stand
  in at a single speed.
<!-- source: docs/manuals/reference/hydraulics/sections/Chapter9-TwoDimensional.md:1443-1471 (retained text); src/engine/2d/solver/ExplicitInertialSolver.cpp:89-114; src/engine/2d/solver/SurfaceSolverFactory.cpp:286-301; src/engine/2d/input/SectionHandlers2D.cpp:311-346 -->

## 9.13 References for this chapter

Audusse, E., Bouchut, F., Bristeau, M.-O., Klein, R., and Perthame, B.
(2004). "A fast and stable well-balanced scheme with hydrostatic
reconstruction for shallow water flows." *SIAM Journal on Scientific
Computing*, 25(6), 2050–2065.

Barth, T. J., and Jespersen, D. C. (1989). "The design and application
of upwind schemes on unstructured meshes." *AIAA Paper* 89-0366, 27th
Aerospace Sciences Meeting, Reno.

Bates, P. D., Horritt, M. S., and Fewtrell, T. J. (2010). "A simple
inertial formulation of the shallow water equations for efficient
two-dimensional flood inundation modelling." *Journal of Hydrology*,
387(1–2), 33–45.

Begnudelli, L., and Sanders, B. F. (2006). "Unstructured grid
finite-volume algorithm for shallow-water flow and scalar transport with
wetting and drying." *Journal of Hydraulic Engineering*, 132(4),
371–384.

Begnudelli, L., and Sanders, B. F. (2007). "Conservative wetting and
drying methodology for quadrilateral grid finite-volume models."
*Journal of Hydraulic Engineering*, 133(3), 312–322.

Belikov, V. V., Ivanov, V. D., Kontorovich, V. K., Korytnik, S. A., and
Semenov, A. Y. (1997). "The non-Sibsonian interpolation: A new method of
interpolation of the values of a function on an arbitrary set of
points." *Computational Mathematics and Mathematical Physics*, 37(1),
9–15.

Bowyer, A. (1981). "Computing Dirichlet tessellations." *The Computer
Journal*, 24(2), 162–166.

Bruwier, M., Archambeau, P., Erpicum, S., Pirotton, M., and Dewals, B.
(2017). "Shallow-water models with anisotropic porosity and merging for
flood modelling on Cartesian grids." *Journal of Hydrology*, 554,
693–709.

de Almeida, G. A. M., Bates, P., Freer, J. E., and Souvignet, M. (2012).
"Improving the stability of a simple formulation of the shallow water
equations for 2-D flood modeling." *Water Resources Research*, 48,
W05528.

de Almeida, G. A. M., and Bates, P. (2013). "Applicability of the local
inertial approximation of the shallow water equations to flood
modeling." *Water Resources Research*, 49(8), 4833–4844.

Delestre, O., Cordier, S., Darboux, F., and James, F. (2012). "A
limitation of the hydrostatic reconstruction technique for Shallow
Water equations." *Comptes Rendus Mathematique*, 350(13–14), 677–681.

Delestre, O., Lucas, C., Ksinant, P.-A., Darboux, F., Laguerre, C., Vo,
T.-N.-T., James, F., and Cordier, S. (2013). "SWASHES: a compilation of
shallow water analytic solutions for hydraulic and environmental
studies." *International Journal for Numerical Methods in Fluids*,
72(3), 269–300.

Gottlieb, S., Shu, C.-W., and Tadmor, E. (2001). "Strong
stability-preserving high-order time discretization methods." *SIAM
Review*, 43(1), 89–112.

Hunter, N. M., Horritt, M. S., Bates, P. D., Wilson, M. D., and Werner,
M. G. F. (2005). "An adaptive time step solution for raster-based
storage cell modelling of floodplain inundation." *Advances in Water
Resources*, 28(9), 975–991.

Jawahar, P., and Kamath, H. (2000). "A high-resolution procedure for
Euler and Navier–Stokes computations on unstructured grids." *Journal of
Computational Physics*, 164(1), 165–203.

Kumar, M., Duffy, C. J., and Salvage, K. M. (2009). "A second-order
accurate, finite volume-based, integrated hydrologic modeling (FIHM)
framework for simulation of surface and subsurface flow." *Vadose Zone
Journal*, 8(4), 873–890.

Large, W. G., and Pond, S. (1981). "Open ocean momentum flux
measurements in moderate to strong winds." *Journal of Physical
Oceanography*, 11(3), 324–336.

Liang, Q., and Marche, F. (2009). "Numerical resolution of
well-balanced shallow water equations with complex source terms."
*Advances in Water Resources*, 32(6), 873–884.

Perot, B. (2000). "Conservation properties of unstructured staggered
mesh schemes." *Journal of Computational Physics*, 159(1), 58–89.

Powell, M. D., Vickery, P. J., and Reinhold, T. A. (2003). "Reduced
drag coefficient for high wind speeds in tropical cyclones." *Nature*,
422, 279–283.

Sanders, B. F., Schubert, J. E., and Gallegos, H. A. (2008). "Integral
formulation of shallow-water equations with anisotropic porosity for
urban flood modeling." *Journal of Hydrology*, 362(1–2), 19–38.

Stelling, G. S., and Duinmeijer, S. P. A. (2003). "A staggered
conservative scheme for every Froude number in rapidly varied shallow
water flows." *International Journal for Numerical Methods in Fluids*,
43(12), 1329–1354.

Thacker, W. C. (1981). "Some exact solutions to the nonlinear
shallow-water wave equations." *Journal of Fluid Mechanics*, 107,
499–508.

Toro, E. F. (2001). *Shock-Capturing Methods for Free-Surface Shallow
Flows*. Wiley, Chichester.

Watson, D. F. (1981). "Computing the n-dimensional Delaunay tessellation
with application to Voronoi polytopes." *The Computer Journal*, 24(2),
167–172.

Wu, J. (1982). "Wind-stress coefficients over sea surface from breeze
to hurricane." *Journal of Geophysical Research*, 87(C12), 9704–9706.

Xia, X., and Liang, Q. (2018). "A new efficient implicit scheme for
discretising the stiff friction terms in the shallow water equations."
*Advances in Water Resources*, 117, 87–97.

Xia, X., Liang, Q., Ming, X., and Hou, J. (2017). "An efficient and
stable hydrodynamic model with novel source term discretization schemes
for overland flow and flood simulations." *Water Resources Research*,
53(5), 3730–3759.

<!-- source: docs/manuals/reference/hydraulics/sections/Chapter9-TwoDimensional.md:1473-1540 (retained entries); new entries cited from src/engine/2d/solver/SweKernels.hpp:17-47 (Audusse, Toro, Liang and Marche), src/engine/2d/solver/DiffusiveKernels.hpp:17-39 (Hunter), src/engine/2d/solver/ExplicitInertialSolver.cpp:1790-1795,1859-1861 (Barth–Jespersen, SSP-RK2), src/engine/2d/solver/InertialKernels.hpp:277-292 (Stelling and Duinmeijer) -->
