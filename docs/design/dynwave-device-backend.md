# Dynamic wave device backend

`DW_BACKEND OMP`, `CUDA`, `HIP` or `SYCL` hands two parts of each `FLOW_ROUTING DYNWAVE` routing step to a Kokkos marcher in the GPU plugin: the Picard loop of `DWSolver::execute` and the Courant step search of `DWSolver::getRoutingStep`. `CPU` and `AUTO`, the default, run the built-in solver, as `FV_BACKEND AUTO` does for the finite-volume router. `OPENSWMM_DW_BACKEND` overrides the option. `DWSolver` stays the one owner of the routing state: the marcher (`dw/DwDeviceMarcher.hpp`, `dw/gpu/KokkosDwMarcher.cpp`) replaces its loops, not the class, and `dw/DwDeviceBinding.cpp` holds the solver's side of the connection.

## Scope and eligibility

`DWSolver::deviceScope` decides once, after `init`, whether the model is inside the device path: junctions and FREE, NORMAL or FIXED outfalls; single-barrel CIRCULAR or RECT_CLOSED conduits without a culvert code, seepage or aquifer coupling; `SURCHARGE_METHOD EXTRAN` or `SLOT`; `NODE_CONTINUITY EXPLICIT`; no Anderson acceleration, unsteady friction, street inlets, virtual or inlet junctions, chamber areas or 2D coupling. A model outside it, or a plugin that is absent or fails to start, runs the CPU solver, and WARNING 111 names the first thing in the way.

Before every step `deviceStepAllowed` checks the inputs that can appear during a run: a 2D-coupled node, 2D surface outfall coupling or tailwater, an outfall stage or conduit seepage forced through the API, an aquifer-coupled conduit. The first one detaches the marcher with WARNING 111 after the solver-only arrays are brought back, and the CPU loop runs from that step on.

## Precision

Every kernel is a function of `dw/DwKernels.hpp`, compiled for the host and the device from one source, in FP64, with the floating-point expressions and evaluation order of the CPU code it mirrors. There is no FP32 path. The only reduction inside the Picard loop counts unconverged nodes in integers. The Courant search reduces the smallest step, then the lowest index holding it, which is the element the CPU loops keep. Results therefore do not depend on the thread count. On the OpenMP target they are the CPU solver's bit for bit. On CUDA they differ in the last bits; which operations cause it (nvcc's multiply-add contraction, the device math library) has not been traced.

## What runs where

| Part of the routing step | Where |
| --- | --- |
| Link geometry, momentum and flow limits, node initialisation, the ordered node-flow gather (no atomics), junction depths and the convergence test, bypassed links, outfall depths | Device, every Picard iteration |
| Step start: `area_old` and bypass flags; the device's own copy of the old node depth, volume and net inflow and the old link flow (the host's old-state roll is compared against it) | Device |
| Courant step terms of every link and node and the search for the smallest | Device; the host keeps the critical-element tally, the minimum-step floor and the rounding |
| Lateral inflows, controls, `initNodeFlows`, start-of-step outfall depths, `updateLinkStates`, the old-state roll | Host |
| Statistics, node totals, mass balance (in the CPU's summation order), quality, runoff and groundwater exchange, report-time output, hot starts, checkpoints | Host |

The marcher keeps every array in one device block with a pinned host mirror. The first call after `bind`, and the first after `DWSolver::invalidateDevice`, uploads the static network and the whole state. Every later call compares the host arrays the loop reads, bit for bit, with the mirror and uploads in one copy the lateral inflows and every element that differs, whichever host code changed it (a control setting, an outfall stage, an API write). After the loop the public node, link and conduit state comes back in one copy, so no host reader sees an old value. Solver-only arrays stay on the device until `DWSolver::pullDeviceState` asks for them; copying a `DWSolver` whose solver-only arrays are current only on the device throws.

On a generated network of 100 000 conduits (90 % CIRCULAR, 10 % RECT_CLOSED) a CUDA routing step takes 12.8 ms on an NVIDIA RTX 4090, against 22.4 ms for the CPU solver on 16 threads of an Intel Core i9-14900K.

## Identity gate

`tests/gpu/check_dw_device_identity.py` runs a deck with `DW_BACKEND CPU` and with a device backend. It requires the same binary output, the same NATIVE end-of-run hot start apart from its save time, the same report apart from wall-clock lines, and a marcher of the requested backend that stepped, on OpenMP with the requested thread count. The `test_engine_dw_device_*` entries run it on the Kokkos OpenMP plugin at one and four threads: two small networks (US and SI units, EXTRAN and SLOT, the three outfall types, also under a variable step), `slot_surcharge`, `si_dw_quality` and `b8_aq_probe`, a run restarted from a mid-run hot start, and a run whose control rules close and open conduits. `Example1` must be refused with WARNING 111. CUDA, HIP and SYCL are not held to bit identity and have no CTest entry.

## Safety

- **Plugin boundary.** Plugin ABI 17 adds `openswmm_make_gpu_dw_marcher` and `openswmm_destroy_gpu_dw_marcher` under the same build contract as the surface solver; the stub plugin returns null. `DWSolver` holds the marcher through a `shared_ptr` whose deleter is the plugin's destroy function. A null or throwing factory leaves the CPU solver with WARNING 111. A marcher call that fails during a run throws, and the engine step returns an error; the run never switches to the CPU in the middle of a step.
- **Threading.** Marcher calls are synchronous and run on the thread that steps the router, as the finite-volume network marcher's do; they do not go through `GpuExecutionOwner`.
- **Rejection and rollback.** A dynamic wave routing step is not rejected and re-run. A checkpoint restore replaces the solver's arrays on the host and calls `invalidateDevice`, so the next step uploads everything.
- **Continuation.** A checkpoint session copies the solver at every accepted step boundary, and the copy pulls every solver-only group first. `USE HOTSTART` sets the host arrays before the first step, which uploads them all. A NATIVE hot start saved during a device run is the CPU solver's, and so is a run restarted from it.
- **CUDA.** Compute Sanitizer memcheck, racecheck, initcheck and synccheck report no error on 77 routing steps of an in-scope network with a variable step, on an RTX 4090 with CUDA 13.0. With leak checking, memcheck reports only the allocations `Kokkos::initialize` makes, which the plugin keeps until the process exits because the Kokkos runtime stays resident; a finite-volume CUDA run reports the same.
