@page hydraulics_ref_ch6_pumps_regulators Chapter 6: Pumps and Regulators

@tableofcontents

\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_

Pumps are used in stormwater and wastewater collection systems to lift
water to a higher elevation so that gravity flow at a reasonable
velocity can be maintained. They are also used to produce pressurized
flow within force mains. Regulators act like valves that restrict the
flow rate along a conduit or out of a storage unit. They can also serve
as diverters that split flow between different branches of a conveyance
system (e.g., between the interceptor and an overflow pipe in a combined
sewer system). Specific types of regulators include orifices, weirs, or
general outlets that differ in their geometry and relationship between
flow and head. This chapter describes how the flow rate through pumps
and regulators is computed for both the dynamic and kinematic wave
models.

## 6.1 Pumps

SWMM treats pumps as links that have a pre-defined relationship between
flow rate *Q* and head *H* or some suitable surrogate. This relationship
is defined by a user-supplied Pump Curve. Table 6-1 depicts the five
types of pump curves that SWMM recognizes. Although not a requirement, a
pump's inlet node would typically be a storage node that represents a
pump station's wet well. An exception would be an inline booster pump
placed inside a force main line under dynamic wave analysis. A sixth
type of pump, called an Ideal pump, does not use a pump curve but
instead has its flow rate equal the inflow rate into its inlet node. It
must be the only outflow link from its inlet node and is used mainly for
preliminary design.

A single point on a Type1 or Type2 curve would typically represent an
operating point for a constant flow positive displacement pump.
Additional points might represent flow rates at different pump speeds or
contributions from additional constant speed pumps running in parallel.
The Type3 curve represents the characteristic curve of a centrifugal
pump operating at some fixed speed, where there is a continuous range of
flows available depending on the head required. The Type4 curve could be
a positive displacement pump with continuous speed control or a
centrifugal pump that lifts water to a more or less fixed elevation so
that the required head depends only on the water level at its inlet
node. A Type5 pump is a variable speed version of the Type3 pump. As the
pump's impeller speed varies relative to some nominal value, flow
changes in direct proportion while head changes in proportion to speed
squared.

Whenever a pump link is encountered in either the dynamic wave or
kinematic wave methods its new flow is found directly from its pump
curve using whatever values were last computed for nodal heads and
volumes.

**Table 6‑1 Pump curves recognized by SWMM**

| **Type** | **Description** | **Image** |
|---|---|---|
| **Type1** | Consists of a series of constant flow rates that apply over a corresponding series of volume intervals at the pump's inlet node. | ![Type 1 pump curve](figures/png/hydraulics_ch6_pump_type1.png) |
| **Type2** | Similar to a Type1 pump except that the fixed flow rate levels vary over a set of depth intervals at the pump's inlet node. | ![Type 2 pump curve](figures/png/hydraulics_ch6_pump_type2.png) |
| **Type3** | A centrifugal pump characteristic curve at some nominal impeller speed represented in a piecewise linear fashion. Flow is a function of the head difference between the inlet and outlet nodes. | ![Type 3 pump curve](figures/png/hydraulics_ch6_pump_type3.png) |
| **Type4** | A variable speed in-line pump where flow varies continuously with inlet node depth. | ![Type 4 pump curve](figures/png/hydraulics_ch6_pump_type4.png) |
| **Type5** | A variable speed version of the Type3 pump where the head v. flow curve shifts position depending on the pump's speed setting. | ![Type 5 pump curve](figures/png/hydraulics_ch6_pump_type5.png) |

For Type1 and Type 2 curves, the curve is searched in step-wise fashion
for the first point whose volume or depth exceeds the volume or depth at
the pump's inlet node. The pump's flow is the flow associated with that
point. For the Type3 and Type5 curves, the flow is determined by first
finding the pair of adjacent data points that bracket the difference in
head between the pump's outlet and inlet nodes and then interpolating a
flow between these points for the given head difference. A similar
lookup procedure is used for the Type4 curve except that water level at
the pump's inlet node is used instead of head difference. A pump's flow
is not allowed to be outside the minimum and maximum values defined by
its pump curve and is not allowed to be negative.

The Type5 pump curve is shifted depending on what relative speed setting
*ω* the pump is currently operating under, where a setting of 1.0
applies to the original user-supplied curve. Following the pump affinity
laws (Sanks et al., 1998), a point with head *H* and flow *Q* on the
original curve becomes \f$\omega^{2}H\f$ and \f$\omega Q\f$, respectively on the
speed-adjusted curve. For the other pump types only the flow value found
from the original curve is multiplied by the speed setting.

Speed settings can be changed during a simulation by using control
rules. The setting can also be used to control pump operation based on
wet well level (e.g., set *ω* to 1 when the level is above a startup
depth and to 0 when below a shutoff depth). The adjusted pump flow is
checked to insure it does not cause the water level at the inlet node to
drop below 0 over the current time step. If the node is a storage node
then the pumping rate cannot exceed *Q*<sub>max</sub> where

\f[Q_{\max} = Q_{in} + \frac{V_{N}}{\Delta t}\f]                 
(6-1)
 
and *Q*<sub>in</sub> is the most recently computed total inflow to the node,
*V*<sub>N</sub> is the node volume at the start of the time step, and *∆t* is the
current time step interval. If the inlet node is not a storage node and
dynamic wave analysis is being made, Equation 3-15a is used with the
current pumping rate to estimate what the inlet node head at the end of
the time step would be. If this head is below the node's invert
elevation then the pumping rate is set equal to the node's current
inflow.

Some additional computational details regarding pumps are as follows:

1.  If the inlet node of a Type1 (flow v. volume) pump is not a storage
    node then it is assigned a virtual wet well whose volume varies
    linearly with depth up to the highest volume on the pump curve at
    full node depth. While the normal non-storage node methods are used
    to update the node's water level, the virtual wet well volume
    corresponding to the node's water level is used to determine the
    pumping rate. Equation 6-1 is also used to limit the pump flow to
    the maximum flow that the node can release.

2.  For dynamic wave modeling:

    a.  Pumps do not contribute any surface area to the node-link
        assemblies at their inlet and outlet nodes.

    b.  For Type3, Type4 and Type5 pump curves the
        \f$\frac{\partial Q}{\partial H}\f$ term used for evaluating a
        surcharged node is the negative of the slope of the line segment
        on which the pumping rate lies. For the other pump types it is
        zero since their line segments have zero slope.

    c.  No under-relaxation is applied to consecutive pump flows at Step
        3 of the iterative solution method described in Section 3.2.

3.  SWMM computes the power consumed in kilowatt-hours by each pump over
    each time step *∆t* as:

\f[Kwh = 0.7457\left( H_{2} - H_{1} \right)\frac{Q\left( \frac{\Delta t}{3600} \right)}{8.814}\f]   
(6-2)

where heads *H*<sub>1</sub> and *H*<sub>2</sub> are in feet, flow *Q* is in cfs, and
time step *∆t* is in seconds. The pump's wire to water efficiency is
not included in this calculation. The power consumption in each time
period is totaled up and reported for each pump in SWMM's Pumping
Summary Report. Also reported are the percent of time each pump is
online and operates at either the lower or upper end of its pump
curve.

## 6.2 Orifices

Orifices are regularly shaped, submerged openings through which flow is
proportional to the square root of the head across the opening. Orifices
are typically used to:

- regulate flow out of detention ponds and other storage facilities

- regulate flow through channels in the form of sluice gates

- divert excess flow from interceptor sewers to overflow structures

- model storm drain inlets.

### 6.2.1 Representation

SWMM represents an orifice as a link between two nodes. The opening can
be oriented either in a vertical plane for a side orifice or in a
horizontal plane for a bottom orifice (see Figure 6-1) and be elevated
some distance above the inlet node's invert. A riser pipe or inlet box
used as an outlet structure in a detention pond can be modeled as a
bottom orifice with a vertical offset. For kinematic wave analysis the
inlet node must be a storage node since this is the only type of node
for which a true hydraulic head is computed. For dynamic wave analysis
it can be any type of node.

![](hydraulics/media/media/image45.png "image45")
<p><span id="_Toc484694735"
class="anchor"></span><strong>Figure 6‑1 Orifice
orientations</strong></p>

The properties of an orifice link include:

- the height of its opening above the invert of its upstream node

- the shape of its opening which can be either circular or rectangular

- the dimensions of its opening (the diameter for a circular orifice or
  the height and width for a rectangular orifice)

- its discharge coefficient (described in more detail below)

- whether or not it contains a flap gate that prevents reverse flow.

The size of the orifice opening can be changed during a simulation by
having its setting adjusted using control rules. An orifice's setting is
the fraction of its full height that remains open (such as would occur
due to the action of lowering or raising a sluice gate above a side
orifice). In this case an additional optional parameter is the time it
takes to fully close a completely open (or fully open a completely
closed) orifice.

### 6.2.2 Flow Rate for Submerged Inlet

Whenever an orifice link is encountered in the dynamic wave or kinematic
wave solution procedure with its inlet side fully submerged its flow
rate *Q* (cfs) can be found using Torricelli's equation (Brater et al.,
1996):

\f[Q = C_{d}A_{O}\sqrt{2gH_{e}}\f]                            
(6-3)

where *C*<sub>d</sub> is a dimensionless orifice discharge coefficient, *A*<sub>O</sub> is
the area of the opening (ft<sup>2</sup>), and *He* is the effective head seen by
the orifice (ft). The following paragraphs describe how each of these
parameters is evaluated.

<u>Discharge Coefficient (*C*<sub>d</sub>)</u>

The most commonly cited value for *C*<sub>d</sub> is 0.6 while 0.4 is recommended
for ragged edge orifices (Federal Highway Administration, 2009). Brater
et al. (1996) review a number of experimental studies that show the
coefficient varying between 0.59 and 0.67 depending on orifice shape,
size, and effective head.

<u>Area of Opening (*A*<sub>O</sub>)</u>

The area of the orifice's opening depends on what its setting is. Let
*ω* be the orifice setting (between 0 and 1) in place at the end of the
previous routing time step and *ω\** be the target setting that was
established the last time that a control rule involving the orifice was
activated. If the time to close/open the orifice, *∆t~O\ ~*, is 0 then
for the current time step ω = *ω\**. Otherwise let *∆ω* be defined as
*ω\* - ω* and *ω* gets updated as follows:

| **Condition** | **Value** | **Equation** |
|---|---|---|
| if \f$\frac{\Delta t}{{\Delta t}_{O}} < \Delta\omega\f$ | \f$\omega + \frac{sgn(\Delta\omega)\Delta t}{{\Delta t}_{O}}\f$ | (6-4) |
| otherwise | \f$\omega^{*}\f$ | |

where *∆t* is the length of the current time step. With the setting
established, the area of the orifice opening is determined using the
methods described in @ref hydraulics_ref_ch5_cross_section "Chapter 5" to find the area of either a circular or
rectangular cross section, depending on orifice shape, at a fraction *ω*
of its full height.

<u>Effective Head (*H*<sub>e</sub>)</u>

The effective head across the orifice depends on whether the water level
on its outflow side is below the orifice opening or not. Let *H*<sub>1</sub> be
the most recently computed head at the orifice's nominal upstream node
and *H*<sub>2</sub> be the same at the nominal downstream node. For kinematic
wave analysis, since the upstream node must be a storage node, *H*<sub>1</sub> is
the water surface elevation in the storage unit while *H*<sub>2</sub> is the
invert elevation of the downstream node. If \f$H_{1} < H_{2}\f$ and the
orifice does not have a flap gate then the head values are reversed (so
*H*<sub>1</sub> has the higher value) and the computed flow will be opposite to
the nominal downstream direction.

With *H*<sub>1</sub> and *H*<sub>2</sub> established the following rules are used to
determine the effective head across the orifice, where *Z*<sub>O</sub> is the
elevation of the bottom of the orifice opening and *Y*<sub>full</sub> is its full
height:

1.  For a side orifice:

| **Condition** | **Value** | **Equation** |
|---|---|---|
| for \f$H_{2} < Z_{O} + \omega\frac{Y_{full}}{2}\f$ | \f$H_{1} - \left( Z_{O} + \omega\frac{Y_{full}}{2} \right)\f$ | (6-5) |
| otherwise | \f$H_{1} - H_{2}\f$ | |

2.  For a bottom orifice:

| **Condition** | **Value** | **Equation** |
|---|---|---|
| for \f$H_{2} \leq Z_{O}\f$ | \f$H_{1} - Z_{O}\f$ | (6-6) |
| otherwise | \f$H_{1} - H_{2}\f$ | |

Figure 6-2 illustrates how *H*<sub>e</sub> is evaluated for a side orifice.

### 6.2.3 Flow Rate for Unsubmerged Inlet

When the water level at the inlet to a side orifice is below the top of
its opening the orifice behaves more like a weir and Equation 6-3 no
longer applies (see Figure 6-3). A similar situation occurs when the
head above a bottom orifice is below some threshold level. For these
cases SWMM determines what the threshold head for weir behavior is and
what the equivalent weir coefficient and crest length should be when
using the standard rectangular weir formula to compute the orifice's
flow rate. The details differ for side and bottom orifices as described
below.

   ![Orifice4.png](hydraulics/media/media/image46.png)   ![Orifice5.png](hydraulics/media/media/image47.png)
                                                                    
     Submerged Upstream Only                            Submerged Both Up and Downstream

**Figure 6‑2 Determination of effective head for an orifice**

![](hydraulics/media/media/image48.png "image48")
<p><span id="_Toc484694737"
class="anchor"></span><strong>Figure 6‑3 Orifice with unsubmerged
inlet</strong></p>

<u>Side Orifices</u>

For a side orifice, weir behavior occurs when the inlet water level is
below the top of the orifice opening. Thus the threshold head *H\** is:

\f[H^{*} = Z_{O} + \omega Y_{full}\f]                         
(6-7)

When the inlet head *H*<sub>1</sub> is below this height the flow through the
orifice can be approximated by using the general weir formula:

\f[Q = C_{W}L\left( H_{1} - Z_{O} \right)^{1.5}\f]                 
(6-8)

where *C*<sub>W</sub> is a weir coefficient (ft<sup>1/2</sup>/sec) and *L* is the crest
length of the equivalent weir (ft). Equating the flow from this equation
to that from the orifice equation 6-3 when \f$H_{1} = H^{*}\f$ and solving
for *C*<sub>W</sub>*L* results in:

\f[C_{W}L = \frac{C_{d}A_{O}\sqrt{g}}{\omega Y_{full}}\f]                 
(6-9)

Thus whenever the upstream head *H*<sub>1</sub> is below *H*\**, flow through the
side orifice can be found using the weir formula 6-8 with *C*<sub>W</sub>*L* given
by Equation 6-9.

<u>Bottom Orifices</u>

For a bottom orifice it is assumed that the threshold inlet head *H\**
for weir flow will be at a point where the flow through the orifice
using both the orifice and general weir equations will be the same. In
equation terms:

\f[C_{d}A_{O}\sqrt{2g}\left( H^{*} - Z_{O} \right)^{0.5} = C_{W}L\left( H^{*} - Z_{O} \right)^{1.5}\f]   
(6-10)

Solving for *H\** results in:

\f[H^{*} = Z_{O} + \frac{C_{d}A_{O}\sqrt{2g}}{C_{W}L}\f]      
(6-11)

In order to evaluate *H*\** values for *C*<sub>W</sub> and *L* must be assigned.
*C*<sub>W</sub> can be set to the commonly cited value of 3.33 ft<sup>0.5</sup>/sec used
for sharp crested weirs (Mays, 2001). *L* can be set to the
circumference of the opening as follows:

| **Opening Type** | **Value** | **Equation** |
|---|---|---|
| for a circular opening | \f$\pi\omega Y_{full}\f$ | (6-12) |
| for a rectangular opening | \f$2\left( b + \omega Y_{full} \right)\f$ | |

where *b* is the fixed width of the rectangular opening. Now *H*\** can
be determined for a given orifice coefficient and opening dimensions.
Whenever the upstream head *H*<sub>1</sub> is below *H*\**, flow through the
bottom orifice can be found using the general weir formula 6-8 with
*C*<sub>W</sub> = 3.33 and *L* given by Equation 6-12.

<u>Tailwater Submergence Correction</u>

As described later on in Section 6.3, whenever the downstream water
level is above a weir's crest the Villemonte equation is applied to
account for the effects of submergence (Brater et al., 1996). So when
the general weir equation 6-8 is used to compute orifice flow and the
downstream head *H*<sub>2</sub> is above the bottom of the orifice opening
*Z*<sub>O</sub>, the following submergence adjustment factor *f*<sub>S</sub> is applied to
the computed flow value:

\f[f_{S} = \left\lbrack 1 - \left( \frac{H_{2}}{H_{1}} \right)^{1.5} \right\rbrack^{0.385}\f]   
(6-13)

In the SWMM 5 code a bottom orifice whose downstream head *H*<sub>2</sub> is
above *Z*<sub>O</sub> uses the head difference *H*<sub>1</sub> - *H*<sub>2</sub> of Equation 6-6
both to decide whether it is in its weir regime and in the weir
formula, and then applies Equation 6-13 as well, so the submergence is
counted twice. Where the two regimes should meet (Equation 6-10) the
flow then jumps by 1/*f*<sub>S</sub>. OpenSWMM keeps this under the default
`NODE_CONTINUITY EXPLICIT`, and does not apply the factor to such an
orifice under `SEMI_IMPLICIT` (Section 3.5 and Figure 3-11 of
@ref hydraulics_ref_ch3_dynamic_wave "Chapter 3").

<u>Crown-Transition Blend for Submerged Side Orifices</u>

Equating Equations 6-3 and 6-8 at *H*<sub>1</sub> = *H*\* (Equation 6-9) makes the
side-orifice rating continuous across its crown only under free outflow
(*H*<sub>2</sub> ≤ *Z*<sub>O</sub>). When tailwater stands between the crest and the
crown (*Z*<sub>O</sub> < *H*<sub>2</sub> < *H*\*), the weir branch applies the
Villemonte factor of Equation 6-13 while the orifice branch switches to
the effective head of Equation 6-5, leaving a nonzero crown mismatch
\f$\Delta Q(H_{2}) = Q_{\text{weir}}(H^{*}, H_{2}) - Q_{\text{orif}}(H^{*}, H_{2})\f$
(an instantaneous −18.9% drop at *r* = 0.97 — observed as a −15.8% step
in the USEPA SWMM #248 benchmark deck and tending to −100% as *r* → 1 —
and a +18.3% upward jump at moderate submergence, *r* = 0.50).

To keep the rating continuous and monotone across the crown, OpenSWMM
(in both the refactored and legacy engines) linearly fades the crown
mismatch to zero over a transition band of width
\f$\Delta_{b} = 0.25\,\omega Y_{\text{full}}\f$ above *H*\* whenever
*Z*<sub>O</sub> < *H*<sub>2</sub> < *H*\*:

\f[Q(H_{1}, H_{2}) = Q_{\text{orif}}(H_{1}, H_{2}) + \Delta Q(H_{2})\left(1 - \frac{H_{1} - H^{*}}{\Delta_{b}}\right), \qquad H^{*} \le H_{1} < H^{*} + \Delta_{b}\f]

where \f$Q_{\text{weir}}(H^{*}, H_{2})\f$ is evaluated by the same weir-regime
and submergence helper used for *H*<sub>1</sub> < *H*\* (including the
`SEMI_IMPLICIT` Villemonte smoothing when active), and
\f$Q_{\text{orif}}(H^{*}, H_{2})\f$ uses the same full-orifice helper used above
the crown (including the `SEMI_IMPLICIT` linear ramp below *δ*). Free
outflow (*H*<sub>2</sub> ≤ *Z*<sub>O</sub>), fully submerged crowns
(*H*<sub>2</sub> ≥ *H*\*), heads above *H*\* + *Δ*<sub>b</sub>, and bottom orifices
are unaffected by the blend.

### 6.2.4 Flap Gate Head Loss Adjustment

When an orifice has a flap gate it adds a small amount of head loss for
flow through the gate. An empirical formula for this head loss was
derived from experiments performed at Iowa State University in the
1930's and published by Armco (1978):

\f[\Delta H = \frac{4U^{2}}{g}\exp\left( - 1.15\frac{U}{\sqrt{H_{\text{eq}}}} \right)\f]
(6-14)

where *∆H* is the head loss added by the flap gate (ft), *U* = *Q*<sub>0</sub>/*A*<sub>O</sub>
is the velocity computed from the pre-loss orifice flow *Q*<sub>0</sub> (ft/sec),
and \f$H_{\text{eq}} = \left(\frac{Q_{0}}{C_{d} A_{O} \sqrt{2g}}\right)^{2}\f$
is the regime-independent equivalent orifice head corresponding to *Q*<sub>0</sub>.
Substituting \f$H_{\text{eq}}\f$ makes the Armco head-loss exponent
regime-independent (\f$U/\sqrt{H_{\text{eq}}} = C_{d}\sqrt{2g}\f$),
turning Equation 6-14 into the constant-*K* form
\f$\Delta H = (4/g)\exp(-1.15\,C_{d}\sqrt{2g})\,U^{2}\f$.
After the orifice's flow *Q*<sub>0</sub> is first computed without flap-gate head
loss, *∆H* is evaluated with Equation 6-14 and subtracted from the
upstream head (*H*<sub>1</sub>′ = *H*<sub>1</sub> − *∆H*), and the complete orifice
flow law — including selection between weir and orifice regimes — is
re-evaluated at (*H*<sub>1</sub>′, *H*<sub>2</sub>). Evaluating *∆H* from
regime-independent quantities and re-selecting the regime from the
reduced upstream head eliminates the weir-to-orifice jump for free
flap-gated side orifices at *H*\* and bottom orifices at *H*\*.
This matches SWMM 5's Armco formula identically in the unblended
full-orifice regime once *H*<sub>1</sub>′ stays above *H*\* (and above
*H*\* + *Δ*<sub>b</sub> for submerged side orifices; within *ΔH* above
*H*\* + *Δ*<sub>b</sub>, *H*<sub>1</sub>′ re-enters the blend band,
changing flow by ~0.06–0.07%). Because SWMM 5 used
\f$U/\sqrt{H_{1} - Z_{O}}\f$ in the weir regime, the regime-independent
exponent reduces the Armco head loss by one to two orders of magnitude
across the entire weir regime (about 7× just below the crown to over
100× at shallow heads, *C*<sub>d</sub> = 0.65), increasing flap-gated
weir-regime flows by up to ~8% (side, *D* = 2 ft, *C*<sub>d</sub> = 0.65:
+5.7% / +7.9% / +5.9% / +3.6% at *H*<sub>1</sub> = 0.5 / 1.0 / 1.5 / 1.9 ft,
tending to zero as head above the crest tends to zero; side *C*<sub>d</sub> = 0.4
up to +6.7%, *C*<sub>d</sub> = 0.8 up to +7.4%; bottom orifice up to +8.1%)
relative to SWMM 5 and prior releases.

### 6.2.5 Dynamic Wave Considerations

Dynamic wave modeling uses the surface area of the links attached to a
node to update the node's head when it is not in a surcharged state (see
@ref hydraulics_ref_ch3_dynamic_wave "Chapter 3"). As an orifice has no length, its contribution to a node's
surface area should be zero. However in older versions of SWMM an
orifice was represented as an equivalent pipe that contributed surface
area to its end nodes just as a real conduit did. To maintain
compatibility with previous versions, SWMM 5 computes a surface area
*A*<sub>SL</sub> for an orifice as

| **Orifice Type** | **Value** | **Equation** |
|---|---|---|
| for a side orifice | \f$W(Y_{O})L_{O}\f$ | (6-15) |
| for a bottom orifice | \f$A\left( \omega Y_{full} \right)\f$ | |

where:

  *Y*<sub>O</sub>      =   depth of flow through the orifice (ft), equal to
                  \f$\min\left( H_{1} - Z_{O}\ ,\ \omega Y_{full} \right)\f$

  *L*<sub>O</sub>      =   equivalent conduit length of the orifice (ft), equal to 
\f[\max\left( 2{\Delta t}_{\max}\sqrt{gY_{full}}\ ,200 \right)\f]

  *∆t*<sub>max</sub>   =   maximum time step assigned by the user to the simulation (sec)

  *W(Y)*      =   width of orifice opening at flow depth *Y* (ft)

  *A(Y)*      =   area of orifice opening at flow depth *Y* (ft)

*W(Y)* and *A(Y)* are evaluated using the formulas from @ref hydraulics_ref_ch5_cross_section "Chapter 5" for
either a circular or closed rectangular cross section shape. Half of
*A*<sub>SL</sub> is assigned to each of the orifice's end nodes providing that
the node is not a storage unit nor has its head below the orifice
opening.

Dynamic wave analysis also needs a value for the derivative of a link's
flow rate with respect to head (*dQ/dH*) when updating the head for a
surcharged node connected to the link (see section 3.3.5). For submerged
headwater orifices that use Equation 6-3 to compute flow rate *Q*, this
derivative is:

\f[\frac{dQ}{dH} = 0.5\frac{Q}{H_{e}}\f]                      
(6-16)

while for unsubmerged headwater orifices that use Equation 6-8 to
compute *Q* it is:

\f[\frac{dQ}{dH} = 1.5\frac{Q}{\left( H_{1} - Z_{O} \right)}\f]   
(6-17)

Under `NODE_CONTINUITY SEMI_IMPLICIT` the flow of a submerged orifice at
nearly equal heads and its derivative follow Section 3.5 and Figure 3-11 of
@ref hydraulics_ref_ch3_dynamic_wave "Chapter 3". Inside the side-orifice
crown-transition blend band (*H*\* ≤ *H*<sub>1</sub> < *H*\* + *Δ*<sub>b</sub>,
*Z*<sub>O</sub> < *H*<sub>2</sub> < *H*\*), the upstream head derivative is
\f$\partial Q / \partial H_{1} = \partial Q_{\text{orif}} / \partial H_{1} - \Delta Q(H_{2}) / \Delta_{b}\f$
(strictly positive across the band under `EXPLICIT` for all openings and
under `SEMI_IMPLICIT` for openings \f$\omega Y_{\text{full}} \gtrsim 0.012\f$ ft;
under `SEMI_IMPLICIT`, very small openings \f$\omega Y_{\text{full}} < 0.0111\f$ ft
can exhibit non-monotonicity in *H*<sub>1</sub> across the blend band even though
the stored *dQ/dH* remains non-negative), and under `SEMI_IMPLICIT` the
stored derivative takes the larger of \f$\left\lvert \partial Q / \partial H_{1} \right\rvert\f$
and \f$\left\lvert \partial Q / \partial H_{2} \right\rvert\f$ to match
the semi-implicit Villemonte path as *H*<sub>2</sub> → *H*\*.

### 6.2.6 Summary of Orifice Computations

The computational steps used to compute flow through an orifice link can
be summarized as follows. At the start of a time step:

1.  If the orifice setting has not yet reached its target value or the
    target value has been changed by a control rule then update the
    setting using Equation 6-4.

2.  If the orifice setting has changed then compute the effective area
    of its opening *A*<sub>O</sub>. For side orifices use Equation 6-7 to compute
    its critical head *H*\* for weir behavior and Equation 6-9 to
    compute its equivalent weir constant *C*<sub>W</sub>*L*. For bottom orifices, use
    Equation 6-12 to find an equivalent weir length *L*, Equation 6-11
    to find the critical head *H*\*, and set the equivalent weir
    constant to 3.33*L*.

For each iteration within a time step that requires computing flow
through the orifice:

1.  Let *H*<sub>1</sub> denote the most recently computed head at the orifice's
    upstream node and *H*<sub>2</sub> be the same at the downstream node. (For
    kinematic wave analysis *H*<sub>2</sub> is the upstream node's invert
    elevation.)

2.  If *H*<sub>1</sub> \< *H*<sub>2</sub> reverse the values so that *H*<sub>1</sub> is the higher
    head and note that reverse flow will occur. If a flap gate blocks
    the flow direction or the driving head is negligible then set its
    flow and *dQ/dH* to 0.

3.  Evaluate the no-flap flow law at (*H*<sub>1</sub>, *H*<sub>2</sub>): if the orifice
    is not submerged on its upstream side (*H*<sub>1</sub> \< *H*\*) use the shared
    weir-regime helper (Equation 6-8 with Equation 6-13 for tailwater
    submergence, plus `SEMI_IMPLICIT` smoothing when active); otherwise
    use Equation 6-5 (side) or 6-6 (bottom) with Equation 6-3 (and the
    `SEMI_IMPLICIT` linear ramp below *δ* when active). For a submerged
    side orifice (*Z*<sub>O</sub> \< *H*<sub>2</sub> \< *H*\*) with
    *H*\* ≤ *H*<sub>1</sub> \< *H*\* + 0.25*ωY*<sub>full</sub>, linearly fade out
    the crown mismatch *ΔQ*(*H*<sub>2</sub>) computed with those same weir and
    orifice helpers and update *dQ/dH* accordingly.

4.  If the orifice has a flap gate then compute *ΔH* from Equation 6-14
    using the pre-loss flow and equivalent orifice head, subtract *ΔH*
    from *H*<sub>1</sub>, and repeat Step 3 at (*H*<sub>1</sub> − *ΔH*, *H*<sub>2</sub>) so
    the weir/orifice regime is selected from the reduced upstream head.

5.  If the orifice has reverse flow then make the computed flow
    negative.

6.  Under dynamic wave analysis use Equation 6-15 to assign a surface
    area to the orifice and report the *dQ/dH* from Equations 6-16,
    6-17, the crown-transition blend, or the `SEMI_IMPLICIT` law as
    applicable.

## 6.3 Weirs

A transverse weir is a barrier with a cut-out placed across a conduit
perpendicular to the direction of flow. A side weir is a cut-out along
the side wall of a conduit parallel to the direction of flow. Flow
through a weir is proportional to the height of water above the weir's
crest raised to a power greater than one. Weirs are used for the same
types of reasons as orifices: to regulate flow out of storage
facilities, to regulate flow through channels, and to divert excess flow
from interceptor sewers to overflow structures. While orifices normally
operate with their inlet sides submerged, weirs normally maintain a free
surface above them.

### 6.3.1 Representation

SWMM represents a weir as a link between two nodes. For kinematic wave
analysis the inlet node must be a storage node since this is the only
type of node for which a true hydraulic head is computed. For dynamic
wave analysis it can be any type of node.

The properties of a weir link include:

- the height of its crest above the invert of its upstream node

- its orientation (transverse or side flow)

- the shape and dimensions of its opening

- the number of end contractions

- its effective weir coefficient

- whether or not it contains a flap gate that prevents reverse flow.

Figure 6-4 shows the different shapes of transverse weirs modeled by
SWMM. The only shape allowed for a side weir is rectangular.

![](hydraulics/media/media/hydraulics-image49.png "image49")
<p><span id="_Toc484694738"
class="anchor"></span><strong>Figure 6‑4 Transverse weir
shapes</strong></p>

A suppressed rectangular weir has its opening extended across the entire
channel while a contracted weir does not. Weirs are also classified as
being sharp-crested or broad-crested. Sharp-crested weirs have a
relatively short crest thickness so that water springs clear of the
crest as it flows over the weir. The crest of a broad-crested weir is
thick enough so that the overflow remains in contact with the crest
surface.

The elevation of a weir's crest can be changed during a simulation by
having its setting adjusted using control rules. A weir's setting *ω* is
the fraction of its full height that remains open after it's crest is
moved up or down, as might occur with a downward opening weir gate or
inflatable dam. At a setting of 1 the weir's crest position is at its
lowest possible value and the full height of its opening is available
for flow. At a value of 0 the crest has been raised so that no opening
height remains and no flow can pass through the weir. At intermediate
settings the crest elevation equals its lowest possible value plus 1 -
*ω* times its full opening height.

### 6.3.2 Transverse Weirs

<u>General Equations</u>

The general equation for free flow over a transverse rectangular weir is
(Brater et al., 1996):

\f[Q = C_{W}L_{e}H_{e}^{3/2}\f]                               
(6-18)

and for a triangular weir is (Brater et al., 1996):

\f[Q = C_{W}\tan\left( \frac{\theta}{2} \right)H_{e}^{5/2}\f]   
(6-19)

In these equations *Q* is the flow rate (cfs), *L*<sub>e</sub> is the effective
crest length (ft), *θ* is the slot angle of a triangular weir, *H*<sub>e</sub> is
the effective head seen by the inflow side of the weir (ft), and *C*<sub>W</sub>*
is a weir coefficient (ft<sup>1/2</sup>/sec). A trapezoidal weir can be treated
as a combination of a rectangular weir and two half-triangular weirs
(Featherstone and Nalluri, 1982) leading to the equations:

\f[Q = Q_{R} + Q_{T}\f]                                     
(6-20a)

\f[Q_{R} = C_{WR}L_{e}H_{e}^{3/2}\f]                        
(6-20b)

\f[Q_{T} = C_{WT}sH_{e}^{5/2}\f]                            
(6-20c)

where *s* is the slope (run / rise) of the trapezoidal side wall and
*C*<sub>WR</sub> and *C*<sub>WT</sub> are the coefficients that apply to the rectangular
and triangular portions of the weir, respectively.

<u>Effective Head</u> (*H*<sub>e</sub>)

The effective head seen by a weir, accounting for its current setting,
is:

\f[H_{e} = H_{1} - \left( Z_{W} + (1 - \omega)Y_{full} \right)\f]   
(6-21)

where *H*<sub>1</sub> is the higher of the heads at the weir's end nodes, *Z*<sub>W</sub>*
is the elevation of the weir's crest when fully open (i.e., when *ω* =
1), and *Y*<sub>full</sub> is the full height of the weir's opening. If *H*<sub>1</sub>*
corresponds to the downstream node of the weir then reverse flow occurs
through the weir unless a flap gate is present in which case the flow is
0. Flow will also be 0 if \f$H_{e} \leq 0.\f$

<u>Effective Crest Length</u> (*L*<sub>e</sub>)

The effective crest length of a rectangular weir is reduced by the
number of end contractions as follows (Mays, 2001):

\f[L_{e} = L - 0.1nH_{e}\f]                                   
(6-22)

where *L* is the actual crest length and *n* = 1 if the weir is placed
away from one side wall, *n* = 2 if it is placed away from both side
walls and *n* = 0 if it occupies the entire width of the conduit (see
Figure 6-4).

When the setting *ω* for a triangular weir is less than 1 its opening
takes the shape of a trapezoidal weir. In this case the trapezoidal weir
equation 6-18 is used with both *C*<sub>WR</sub> and *C*<sub>WT</sub> set equal to the
weir's original coefficient, the side wall slope *s* set equal to
\f$\tan\left( \frac{\theta}{2} \right)\f$ and the effective length becomes:

\f[L_{e} = 2s(1 - \omega)Y_{full}\f]                          
(6-23)

This equation is also used for a trapezoidal weir whose setting is less
than 1.

<u>Weir Coefficient</u> (*C*<sub>W</sub>)

The standard weir coefficient *C*<sub>W</sub> for a sharp crested rectangular
weir is 3.33 ft<sup>1/2</sup>/sec (Mays, 2001). For
\f$\frac{H_{W}}{L} > \frac{1}{3}\f$ the coefficient has been found to vary
with effective head and weir sizing and placement (Bureau of
Reclamation, 2001). The Kindsvater-Carter method (Bureau of Reclamation,
2001) expresses this dependence with the following formula:

\f[C_{W} = c1\left( \frac{H_{W}}{Z_{W}} \right) + c2\f]       
(6-24)

where the constants *c1* and *c2* vary with the ratio of the crest
length *L* to the full width *b* of the cross section in which the weir
is placed as listed in Table 6-2.

Broad crested weir behavior is considered to occur when the ratio of the
water level above the crest to the crest thickness exceeds a certain
limit. Limits of 1 to 2 have been proposed by Brater et al. (1996), 15
by French (1985), and 2 to 20 by the Bureau of Reclamation (2001). Table
6-3 is a compilation of broad-crested weir coefficients synthesized by
Brater and King (1976) from several different experimental studies. It
shows the dependence of the coefficient on both head and breadth of
crest. Above a ratio of about 2 the weir behaves as sharp-crested with a
coefficient of 3.32. For ratios below 0.5 the coefficient approaches
2.63.

**Table 6‑2 Kindsvater-Carter constants for rectangular weir coefficient**

| **L/b** | **c1 (ft<sup>1/2</sup>/sec)** | **c2 (ft<sup>1/2</sup>/sec)** |
|---|---|---|
| 0.2 | -0.0087 | 3.152 |
| 0.4 | 0.0317 | 3.164 |
| 0.5 | 0.0612 | 3.173 |
| 0.6 | 0.0995 | 3.178 |
| 0.7 | 0.1602 | 3.182 |
| 0.8 | 0.2376 | 3.189 |
| 0.9 | 0.3447 | 3.205 |
| 1.0 | 0.4000 | 3.220 |

The standard value for the triangular weir coefficient *C*<sub>W</sub> is 2.5
ft<sup>1/2</sup>/sec (Mays, 2001). Figure 6-5 shows the variation of *C*<sub>W</sub> (in
ft<sup>1/2</sup>/sec ) with head over the weir *H*<sub>W</sub> (in feet) presented by
Brater and King (1976). The range of coefficients is rather small, from
2.5 up to 2.8.

> ![CWT.png](hydraulics/media/media/hydraulics-image50.png)

**Figure 6‑5 Coefficient for triangular weirs (from Brater and King, 1976)**

**Table 6‑3 Rectangular broad-crested weir coefficients (ft<sup>1/2</sup>/sec)**

| **Head (ft)** | **0.5** | **0.75** | **1.00** | **1.5** | **2.0** | **2.5** | **3.00** | **4.00** | **5.00** | **10.00** | **15.00** |
|---|---|---|---|---|---|---|---|---|---|---|---|
| **0.2** | 2.80 | 2.75 | 2.69 | 2.62 | 2.54 | 2.48 | 2.44 | 2.38 | 2.34 | 2.49 | 2.68 |
| **0.4** | 2.92 | 2.80 | 2.72 | 2.64 | 2.61 | 2.60 | 2.58 | 2.54 | 2.50 | 2.56 | 2.70 |
| **0.6** | 3.08 | 2.89 | 2.75 | 2.64 | 2.61 | 2.60 | 2.68 | 2.69 | 2.70 | 2.70 | 2.70 |
| **0.8** | 3.30 | 3.04 | 2.85 | 2.68 | 2.60 | 2.60 | 2.67 | 2.68 | 2.68 | 2.69 | 2.64 |
| **1.0** | 3.32 | 3.14 | 2.98 | 2.75 | 2.66 | 2.64 | 2.65 | 2.67 | 2.68 | 2.68 | 2.63 |
| **1.2** | 3.32 | 3.20 | 3.08 | 2.86 | 2.70 | 2.65 | 2.64 | 2.67 | 2.66 | 2.69 | 2.64 |
| **1.4** | 3.32 | 3.26 | 3.20 | 2.92 | 2.77 | 2.68 | 2.64 | 2.65 | 2.65 | 2.67 | 2.64 |
| **1.6** | 3.32 | 3.29 | 3.28 | 3.07 | 2.89 | 2.75 | 2.68 | 2.66 | 2.65 | 2.64 | 2.63 |
| **1.8** | 3.32 | 3.31 | 3.31 | 3.07 | 2.88 | 2.74 | 2.68 | 2.66 | 2.65 | 2.64 | 2.63 |
| **2.0** | 3.32 | 3.30 | 3.30 | 3.03 | 2.85 | 2.76 | 2.72 | 2.68 | 2.65 | 2.64 | 2.63 |
| **2.5** | 3.32 | 3.31 | 3.31 | 3.28 | 3.07 | 2.89 | 2.81 | 2.72 | 2.67 | 2.64 | 2.63 |
| **3.0** | 3.32 | 3.32 | 3.32 | 3.32 | 3.20 | 3.05 | 2.92 | 2.73 | 2.66 | 2.64 | 2.63 |
| **3.5** | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 3.19 | 2.97 | 2.76 | 2.68 | 2.64 | 2.63 |
| **4.0** | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 3.07 | 2.79 | 2.70 | 2.64 | 2.63 |
| **4.5** | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 2.88 | 2.74 | 2.64 | 2.63 |
| **5.0** | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 3.07 | 2.79 | 2.64 | 2.63 |
| **5.5** | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 3.32 | 2.88 | 2.64 | 2.63 |


### 6.3.3 Rectangular Side Weirs

Flow through a rectangular side weir is a case of spatially varied flow
with decreasing discharge and varying flow depth with distance along the
weir. Mays (2001) cites a number of different studies that have
developed discharge equations for side weirs where both the head and
weir coefficient vary spatially. Unfortunately these approaches are too
complex to implement in a program like SWMM. The empirical Engels
equation (Metcalf & Eddy, Inc. 1972) is used instead:

\f[Q = C_{W}L_{e}^{0.83}H_{e}^{1.67}\f]                       
(6-25)

Where flow *Q* is in cfs, length *L*<sub>e</sub> and head *H*<sub>e</sub> are in feet, and
*C*<sub>W</sub> is in ft<sup>1/2</sup>/sec. (It should be noted that previous versions of
SWMM used an incorrect form of this equation that had the exponent on
*L*<sub>e</sub> equal to 1.0)

Equation 6-25 applies to positive flow through the weir. For reverse
flow the standard rectangular weir equation 6-18 is used. *C*<sub>W</sub> was
assigned a value of 3.32 in the original Engels equation. Brunner (2014)
notes that side weir coefficients should be lower than the typical
values used for transverse weirs, and suggests a range of 1.5 to 2.6 for
weirs that model levees or roadways along natural channels.

### 6.3.4 Submerged Weir Flow 

As shown in Figure 6-6, submerged weir flow occurs when the water level
on the downstream side of the weir (*H*<sub>2</sub>) is above the crest elevation
(*Z*<sub>W</sub>). Under this condition weir flow is related not only to the head
on the upstream side of the weir (*H*<sub>1</sub>) but also to *H*<sub>2</sub> and *Z*<sub>W</sub>*
(Brater et al., 1996). These effects are commonly accounted for by
applying an adjustment factor *f*<sub>S</sub> developed by Villemonte (1947) to
the flow computed using the free flow equation:

\f[f_{S} = \left\lbrack 1 - \left( \frac{H_{2}}{H_{1}} \right)^{n} \right\rbrack^{0.385}\f]   
(6-26)

where *n* is the exponent on head used in the weir flow equation and the
heads *H*<sub>1</sub> and *H*<sub>2</sub> are in feet. For transverse rectangular weirs
(Equation 6-18) it is 3/2, for side weirs (Equation 6-25) it is 1.67,
and for triangular weirs (Equation 6-19) it is 5/2. For trapezoidal
weirs separate submergence factors are computed for the rectangular flow
portion (*Q*<sub>R</sub> in Equation 6-20b with *n* = 3/2) and for the triangular
flow portion (*Q*<sub>T</sub> in Equation 6-20c with *n* = 5/2).

![](hydraulics/media/media/hydraulics-image51.png "image51")
<p><span id="_Toc484694740"
class="anchor"></span><strong>Figure 6‑6 Definitions of submerged and
surcharged weir flow</strong></p>

### 6.3.5 Surcharged Weir Flow

As shown in Figure 6-4, the weirs modeled by SWMM assume that the top of
the flow opening extends to the top of the structure that houses the
weir. If this structure is an open channel then the highest head that
the weir can see is \f${\omega Y}_{full}\f$ where *ω* reflects the weir's
current setting. If the structure encloses the weir from above, such as
in a sewer pipe, then the head on the upstream side of the weir can
exceed the structure's crown elevation causing the weir to become
surcharged (see Figure 6-6). In this case the weir acts as an orifice
and its flow should be evaluated using the equivalent of Equation 6-3:

\f[Q = C_{d}A_{O}\sqrt{2gH_{e}} = C_{O}\sqrt{H_{e}}\f]                 
(6-27)

where *C*<sub>O</sub> is an equivalent orifice constant with units of
ft<sup>5/2</sup>/sec.

*C*<sub>O</sub> can be evaluated by setting Equation 6-27 equal to the
appropriate weir equation (6-18, 6-19, 6-20, or 6-25 depending on weir
type) evaluated at a weir head 
\f[H_{e} = {\omega Y}_{full}\f] 
for which the corresponding orifice head would be 
\f[\frac{{\omega Y}_{full}}{2}\f]
. The result is:

\f[C_{O} = \frac{Q_{W}\left( {\omega Y}_{full} \right)}{\sqrt{\frac{{\omega Y}_{full}}{2}}}\f]                 
(6-28)

where 
\f[Q_{W}\left( {\omega Y}_{full} \right)\f]
is the flow in cfs from the relevant weir equation for a head of \f${\omega Y}_{full}\f$ feet. The
constant *C*<sub>O</sub> is re-evaluated each time a weir's setting changes.

Thus if the user indicates that a weir is allowed to surcharge, then
whenever the upstream head *H*<sub>1</sub> is above *Z*<sub>W</sub> + *Y*<sub>full</sub> its flow is
computed using Equation 6-27. The head *H*<sub>e</sub> to be used in this
equation is computed as follows. Let *H\** be the head corresponding to
the elevation at half of the weir's opening height, i.e.:

\f[H^{*} = Z_{W} + (1 - \omega)Y_{full} + \frac{\omega Y_{full}}{2}\f]   
(6-29)

Then

| Condition | Value | Equation |
|---|---|---|
| for \f$H_{2} < H^{*}\f$ | \f$H_{1} - H^{*}\f$ | (6-30) |
| otherwise | \f$H_{1} - H_{2}\f$ | |

In addition, the correction for weir submergence is not applied.

When the tailwater stands between the current crest and the crown
(\f$Z_{C} < H_{2} < H_{C}\f$, with \f$Z_{C} = Z_{W} + (1-\omega)Y_{full}\f$ and
\f$H_{C} = Z_{W} + Y_{full}\f$) the submerged weir equation and Equation 6-27
disagree at the crown: the flow would jump upward for moderate tailwater and
drop for high tailwater (for a transverse weir, by +18.3 % at half the opening
height and by \-18.9 % at 0.97 of it). SWMM therefore fades out the difference
at the crown,

\f[\Delta Q = Q_{W,\text{sub}}\left( H_{C}, H_{2} \right) - Q_{orif}\left( H_{C}, H_{2} \right)\f]

linearly over \f$\Delta_{b} = 0.25\,\omega Y_{full}\f$ above the crown:

\f[Q = Q_{orif}\left( H_{1}, H_{2} \right) + \Delta Q \left( 1 - \frac{H_{1} - H_{C}}{\Delta_{b}} \right), \quad H_{C} \leq H_{1} < H_{C} + \Delta_{b}\f]

Here \f$Q_{W,\text{sub}}(H_{C}, H_{2})\f$ is the submerged weir discharge of
Section 6.3.4 evaluated with heads above the current crest \f$Z_{C}\f$ using the
weir type's own end contractions and per-component submergence factors (for a
trapezoidal weir, summing its rectangular and triangular submerged terms; for a
partly open V-notch weir, using the trapezoidal free-flow geometry with the
5/2 exponent on its primary term; for a reversed side-flow weir, using the
transverse free-flow rating with the 5/3 submergence exponent), and
\f$Q_{orif}\f$ is Equation 6-27 with the head of Equation 6-30. A side weir's
crown target is taken in the forward direction, the one that defines
*C*<sub>O</sub>; under reverse flow it keeps the difference between Equations
6-18 and 6-25 at the crown that it also has with a free outfall. Free outflow,
weirs that cannot surcharge (including roadway weirs), and under `EXPLICIT`
tailwater at or above the crown or upstream heads outside the band are not
affected. Under `NODE_CONTINUITY SEMI_IMPLICIT`, the linear surcharged-orifice
ramp has width \f$d = \min(0.05\text{ ft},\, \omega Y_{full}/2)\f$, keeping
discharge continuous across the crown and midpoint for openings below 0.1 ft
(above the 0.0001 ft dry cutoff), with a slope change from
\f$C_{O}/\sqrt{d}\f$ to \f$C_{O}/(2\sqrt{d})\f$ at \f$H_{e} = d\f$; for
openings below 0.1 ft this also modifies `SEMI_IMPLICIT` flow wherever the
head-difference ramp applies (\f$H_{2} \geq H_{\text{mid}}\f$ and
\f$H_{1} - H_{2} < 0.05\text{ ft}\f$, including outside the blend band regardless
of whether \f$H_{2}\f$ is below or above the crown).

### 6.3.6 Flap Gate Head Loss Adjustment

When a weir has a flap gate it adds a small amount of head loss for flow
through the gate. The Armco formula of Section 6.2.4 is used to compute this
head loss for weirs, with the size of the gate opening under the root:

\f[\Delta H = \frac{4U^{2}}{g}\exp\left( - 1.15\frac{U}{\sqrt{d}} \right)\f]   
(6-31)

where *∆H* is the head loss added by the flap gate (ft), *U* is the
velocity through the weir (ft/sec) and *d* is the wetted depth of the opening
(ft): \f$H_{1}\f$ less the crest elevation for normal weir flow, and the full
height of the opening \f$\omega Y_{full}\f$ once \f$H_{1}\f$ is above the crown.
The formula comes from tests on circular gates, where *d* was the diameter of
the outlet (Armco, 1978). Orifices use the effective head there instead
(Section 6.2.4). To evaluate the velocity term in
this equation one needs to know the effective area *A*<sub>e</sub> of flow over
the weir. This area equals

| Condition | Value | Equation |
|---|---|---|
| for normal weir flow | \f$A\left( H_{W} + y_{C} \right) - A\left( y_{C} \right)\f$ | (6-32) |
| for surcharged weir flow | \f$A\left( Y_{full} \right) - A\left( y_{C} \right)\f$ | |

where *Y*<sub>full</sub> is the full height of the weir opening, *y*<sub>C</sub> is the
distance that the weir crest has been raised due to the current setting
(equal to \f$(1 - \omega)Y_{full}\f$ ), and *A(y)* is the area of the weir
opening at flow depth *y*. The latter quantity is found using the
geometry functions described in @ref hydraulics_ref_ch5_cross_section "Chapter 5" for either a rectangular,
triangular, or trapezoidal shape. Knowing *A*<sub>e</sub>, \f$U = \frac{Q}{A_{e}}\f$,
where the flow *Q* has been determined using the methods described in
the previous sections.

For a weir that is not allowed to surcharge, the flow is first computed without
this additional head loss, *∆H* is computed with Equation 6-31 and subtracted
from *H*<sub>e</sub>. Then the flow is re-computed, this time using the adjusted
value of effective head.

For a weir that is allowed to surcharge, *∆H* is subtracted from the upstream
head and the flow is the one that reproduces its own head loss:

\f[Q = Q\left( H_{1} - \Delta H(Q),\; H_{2} \right)\f]

where \f$Q(H_{1}, H_{2})\f$ is the flow without the gate, submergence and the
fade-out of Section 6.3.5 included, with the weir or orifice regime selected
from the reduced head. The solution lies between zero and the flow without the
gate and is found by false position. Because *d* and *A*<sub>e</sub> are the same
on both sides of the crown, the flow is continuous there.

SWMM 5 made a single correction for these weirs too. With both heads above the
crown that correction could exceed the whole head difference, and SWMM 5 then
shut the gate. This happened below a head difference of about 3 % of the opening
height: 0.13 ft for a side-flow weir 5 ft high and 10 ft wide with *C*<sub>W</sub>
= 3.3. **A drowned flap gate now passes flow there**, 40 cfs at 0.09 ft in this
example. The flow is 6 to 7 % above that of SWMM 5 at a head difference of 10 % of
the opening height, and within 1.5 % of it from 15 % on. With a free outfall the
two differ by at most 0.6 %.

A drowned gate between two surcharged junctions with almost equal heads can carry
an oscillating net flow under `NODE_CONTINUITY EXPLICIT`. The head difference is
then no larger than `HEAD_TOLERANCE` (0.005 ft by default), and the gate lets only
one direction through. A tighter tolerance with a shorter routing step, or
`SEMI_IMPLICIT`, reduces this flow.

### 6.3.7 Dynamic Wave Considerations

A weir does not contribute any surface area to its end nodes under
dynamic wave modeling. The derivative of its flow rate with respect to
head *(dQ/dH)*, used when updating the head of a surcharged end node
(see section 3.3.5), is computed using the formulas in Table 6-4.

**Table 6‑4 Formulas for flow derivatives of various types of weirs**

| **Weir Type** | **Flow Derivative *(dQ/dH)*** |
|---|---|
| Transverse Rectangular | \f$1.5\frac{\vert Q \vert}{H_{e}}\f$ |
| Side Flow Rectangular: | |
| &nbsp;&nbsp;&nbsp;&nbsp;a. \f$Q \geq 0\f$ | \f$1.67\frac{\vert Q \vert}{H_{e}}\f$ |
| &nbsp;&nbsp;&nbsp;&nbsp;b. \f$Q < 0\f$ | \f$1.5\frac{\vert Q \vert}{H_{e}}\f$ |
| Transverse Triangular: | |
| &nbsp;&nbsp;&nbsp;&nbsp;a. Fully open (*ω* = 1) | \f$2.5\frac{\vert Q \vert}{H_{e}}\f$ |
| &nbsp;&nbsp;&nbsp;&nbsp;b. Partly open (*ω* < 1) | \f$1.5\frac{\vert Q_{R} \vert}{H_{e}} + 2.5\frac{\vert Q_{T} \vert}{H_{e}}\f$ |
| Transverse Trapezoidal | \f$1.5\frac{\vert Q_{R} \vert}{H_{e}} + 2.5\frac{\vert Q_{T} \vert}{H_{e}}\f$ |

Note: For trapezoidal openings, *Q*<sub>R</sub> is the flow through the central
rectangular portion and *Q*<sub>T</sub> is the flow through the triangular end
portions (see Equation 6-20).

These derivatives are taken before the submergence factor of Equation
6-26. A surcharged weir uses the base orifice derivative \f$Q_{orif}/(2H_{e})\f$
on its square-root branch (or the linear ramp slope \f$C_{O}/\sqrt{d}\f$ on its
`SEMI_IMPLICIT` ramp of width \f$d = \min(0.05\text{ ft},\, \omega Y_{full}/2)\f$);
within the fade-out band of Section 6.3.5 the slope \f$\Delta Q / \Delta_{b}\f$
is subtracted from that base orifice derivative, and under
`NODE_CONTINUITY SEMI_IMPLICIT` the stored slope is
\f$\max(|\partial Q/\partial H_{1}|,\, |\partial Q/\partial H_{2}|)\f$. For a
flap-gated surcharging weir, the derivative \f$Q'\f$ of that law at the reduced
head \f$H_{1} - \Delta H\f$ is divided by \f$1 + Q'\, d\Delta H/dQ\f$ where the
head loss grows with the flow (\f$1.15\, U < 2\sqrt{d}\f$), since only part of a
rise in head then reaches the law. Under `NODE_CONTINUITY SEMI_IMPLICIT` the flow of a submerged
or surcharged weir at nearly equal heads and its derivative follow Section
3.5 and Figure 3-11 of @ref hydraulics_ref_ch3_dynamic_wave "Chapter 3".

### 6.3.8 Summary of Weir Computations

The computational steps used to compute flow through a weir link can be
summarized as follows. If the weir is allowed to surcharge and its
setting *ω* changes at the start of a time step then use Equation 6-28
to compute an equivalent orifice coefficient *C*<sub>O</sub> to use during
surcharge conditions. For each iteration within a time step that
requires computing flow through the weir:

1.  Let *H*<sub>1</sub> denote the most recently computed head at the weir's
    upstream node and *H*<sub>2</sub> be the same at the downstream node. (For
    kinematic wave analysis *H*<sub>2</sub> is the downstream node's invert
    elevation.)

2.  If *H*<sub>1</sub> \< *H*<sub>2</sub> reverse the values so that *H*<sub>1</sub> as the higher
    head and note that reverse flow will occur. If the weir has a flap
    gate or *H*<sub>1</sub> is below the weir crest then set its flow to 0.

3.  If the head *H*<sub>1</sub> is above the top of the weir's opening and the
    weir is allowed to surcharge then use the equivalent orifice
    equation 6-27 to find its flow where the effective head is found
    from Equations 6-29 and 6-30, and apply the fade-out of Section 6.3.5
    for a tailwater between the crest and the crown.

4.  Otherwise use Equation 6-21 to find the effective head on the weir
    and either Equation 6-18, 6-19, 6-20, or 6-25, depending on weir
    type, to find its flow rate.

5.  If the weir is not surcharged use Equation 6-26 to correct the flow
    for any tailwater submergence.

6.  If the weir has a flap gate then use Equation 6-31 to adjust the head
    and repeat the flow calculation. For a weir allowed to surcharge, repeat
    steps 3 to 5 with the reduced upstream head until the flow reproduces
    its own head loss (Section 6.3.6).

7.  If the weir has reverse flow then make the computed flow negative.

8.  Under dynamic wave analysis use the formulas in Table 6-4 to compute
    \f$\frac{dQ}{dH}\f$ for the weir.

## 6.4 Outlets

SWMM's outlet link is a generic type of flow regulator with a user
defined rating curve that relates flow rate to effective head. It can be
used in cases where the head-flow relationships that SWMM uses for
orifice or weir links do not apply. Some examples would be:

- a side orifice using the Smith and Coleman weir equation, where flow
  rate varies with head raised to the 1.645 power (Metcalf & Eddy, Inc.,
  1972),

- a perforated riser pipe with a grate on top used as a detention pond
  outlet structure,

- a vortex-type flow regulator (Hydro International, 2009; Faram et
  al., 2010) that provides more precise flow control than do standard
  orifices (see Figure 6-7).

For kinematic wave analysis the outlet's upstream node must be a storage
node since this is the only type of node for which a true hydraulic head
is computed. For dynamic wave analysis it can be any type of node.

The properties of an outlet link include:

- the height of its offset above the invert of its upstream node

- a rating curve that defines the relationship between head and the
  resulting flow rate

- whether head is defined by just the water level at the upstream node
  of the link or by the difference in head between its upstream and
  downstream nodes

- whether or not it contains a flap gate that prevents reverse flow.

An outlet link can also have a flow setting between 0 and 1 that can be
modified by control rules. The setting serves as a multiplier applied to
the flow determined from the outlet's rating curve.

The rating curve can be defined either as an analytical power law
function or a tabular listing of points on the curve. The analytical
power function has the form:

\f[Q = aH_{e}^{b}\f]                                          
(6-33)

where *Q* is flow rate (cfs), *H*<sub>e</sub> is the effective head (ft), and *a*
and *b* are user-supplied constants. The tabular rating curve consists
of pairs of head (*H*<sub>e</sub>) and flow (*Q*) values for points that the user
chooses to represent the shape of the outlet's rating curve.

![](hydraulics/media/media/hydraulics-image52.png "image52")
<p><span id="_Toc484694741"
class="anchor"></span><strong>Figure 6‑7 Rating curve for a vortex
device compared to an orifice</strong></p>

The following steps are used whenever the flow through an outlet link
must be computed:

1.  Let *H*<sub>1</sub> denote the most recently computed head at the outlet's
    upstream node and *H*<sub>2</sub> be the same at the downstream node. (For
    kinematic wave analysis *H*<sub>2</sub> is the downstream node's invert
    elevation.)

2.  If *H*<sub>1</sub> \< *H*<sub>2</sub> reverse the values so that *H*<sub>1</sub> has the higher
    head and note that reverse flow will occur. If the outlet has a flap
    gate or *H*<sub>1</sub> is below the outlet's offset elevation then set its
    flow to 0.

3.  For dynamic wave modeling, if the outlet's rating curve is based on
    head difference then compute an effective head on the outlet as
    \f$H_{e} = H_{1} - max\left( H_{2},\ \ \ Z_{O} \right)\f$ where *Z*<sub>O</sub>*
    is the outlet's offset elevation. Otherwise \f$H_{e} = H_{1} - Z_{O}\f$.

4.  For an analytical rating curve use Equation 6-33 to compute the
    outlet's flow rate *Q*. For a tabular rating curve find the adjacent
    head values in the table that bracket *H*<sub>e</sub> and use linear
    interpolation to find a corresponding flow rate *Q*. (If *H*<sub>e</sub> is
    below the first entry in the table then use the first entry's flow
    value. If it is above the last entry then use the last entry's flow
    value.)

5.  Multiply *Q* by whatever outlet setting is currently in effect and
    change its sign if reverse flow occurs.

Under dynamic wave analysis an outlet's \f$\frac{dQ}{dH}\f$ is 0. Under
`NODE_CONTINUITY SEMI_IMPLICIT`, below an effective head of 0.05 ft the
flow instead runs linearly from zero to its rated value at 0.05 ft, and
\f$\frac{dQ}{dH}\f$ is the slope of that line (Section 3.5 and Figure 3-11 of
@ref hydraulics_ref_ch3_dynamic_wave "Chapter 3").



