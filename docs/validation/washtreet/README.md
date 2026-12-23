# WASHTREET street wash-off: laboratory validation record

Prepared 23 December 2026. A full-scale 36 m² street section with a rainfall
simulator, two gully pots and a pipe system (University of A Coruña) is
compared with a coupled 2D-1D OpenSWMM model carrying three sediment classes
as a reaction system.

**Result.** The clear-water model meets its thresholds for all four measured
flows at 80 mm/h (calibration), misses one of four at 50 mm/h and three of four
at 30 mm/h (predictions). The sediment model does not qualify. For the finest
sediment (D1) the TSS entering the gully pots is reproduced at 50 mm/h
(calibration) and 80 mm/h (prediction), but not at 30 mm/h. For the four coarser
sediments the pot loads are too low and almost nothing reaches the pipe outlet.
No outlet pollutograph meets its thresholds. Engine mass balances close within
0.27 % in every run, so the misfit is in the closure and its parameters, not in
lost mass.

- [Review: what matched, what did not, and why](review.md)
- [Thresholds, written before scoring](acceptance.json) and [summary of results](results_summary.json)
- [Source, licence, file checksums](provenance.yaml)
- Hydraulics: [metrics](hydraulic_metrics.csv), [series](hydraulic_comparison.csv), [calibration grid](hydraulic_calibration.csv)
- Identifiability: [before fitting](identifiability_prior.csv), [at the fitted values](identifiability_calibrated.csv), with matrices in the `.json` files
- Wash-off: [metrics per test](washoff_metrics.csv), [simulated series](washoff_simulated_series.csv), [size shift per test](size_shift.csv) and [per condition](size_shift_by_condition.csv), [engine closure](engine_closure.csv), [calibration path](sediment_calibration.csv)
- Figures: [hydrographs](figures/hydrographs.png), [pollutographs](figures/pollutographs.png) (10 of 15 conditions; D2 at all rains, D3 and D4 at 30 mm/h are in the tables only), [mass balance](figures/mass_balance.png), [size shift](figures/size_shift.png)

## Data inventory (measured in the laboratory)

| Item | Content |
|---|---|
| Street | 4.5 m roadway and 1.2 m sidewalk, 5.8 m along the curb, 0.15 m curb; about 2 % across and 0.5 % along |
| Elevation | 210 levelled points; 1.4 million point SfM cloud, about 3 mm below the levelled points on the road (scatter 7 mm) |
| Rain | nominal 30, 50, 80 mm/h for 5 min; intensity maps from 144 vessels on a 0.5 m grid (means 27.3, 44.5, 63.9 mm/h) |
| Gully pots | two, 0.3 x 0.3 m, 0.28 m deep, outlet 0.098 m above the floor |
| Pipes | 85 mm (5.30 m at 1.7 %, 5.25 m at 0.87 %) and 190 mm (3.72, 1.23, 2.93 m at 0.52 to 0.58 %); no roughness given |
| Hydraulic tests | 6 (HY01 to HY06), one per rain with pots disconnected and one connected; flow at 2 Hz, 6 pipe and 6 surface depths at 5 Hz, 600 s |
| Wash-off tests | 23 of 30 planned (ST01 to ST30): 5 sediments, 3 rains; `_GP` tests sample at the pots and the outlet, `_O` replicates only at the outlet |
| Sediment | 2557 kg/m³; d10/d50/d90 in µm: D1 8/30/63, D2 60/99/143, D3 93/144/200, D4 183/274/373, D5 31/165/323 |
| Initial load | 99.44 g in four strips along the curb: 104.0, 13.3, 2.6, 0.6 g/m² (0 to 0.15, to 0.30, to 1.0, to 2.0 m) |
| TSS | typically 11 to 13 grab samples per point at each pot entrance and at the pipe outlet; outlet turbidity converted to TSS |
| Particle size | complete laser-diffraction distributions of samples from **both** the pot entrances (56 and 54 samples) and the pipe outlet (95), and of every collected mass |
| Final masses | surface (7 areas), each pot, outflow channel, pipes; the source has subtracted a mean concrete dust mass from 8 blank tests. Export is not weighed: here it is flow times TSS |

Not in the data: pipe roughness, channel width, outlet TSS sampled upstream of
the 0.4 m measuring deposit, bed load, seven of the thirty tests (ST04, 06, 08,
14, 16, 18, 28), flow and turbidity for ST05, usable turbidity for ST20 and ST30, sizes for
ST23 and ST24. LSPIV velocities are in a separate data set and were not used.
Recovered mass is 81 g in ST01 and 90 to 105 g in the others; two replicates
of the same condition differ by up to 11 g on the surface (ST11, ST12).

## Reproduce

Needs the engine CLI at `build/sed/bin/RelWithDebInfo/openswmm` (path in
`scripts/washtreet.py`), Python with numpy, scipy, pandas, h5py and matplotlib,
and `bsdtar` for the `.rar`. Run from this directory. All run files stay in
`build/sed/washtreet_run/` for review.

```
./fetch_data.sh                                     # downloads and verifies data_raw/
W=../../../build/sed/washtreet_run
for f in 2_Rain_intensity_maps.zip 3_Elevation_data.zip 5_Hydraulic_tests.rar 7_Wash-off_tests.zip; do
  mkdir -p $W/extracted/${f%.*} && bsdtar -xf data_raw/$f -C $W/extracted/${f%.*}
done
mkdir -p $W/decks
python3 -I scripts/build_model.py $W/extracted $W/decks          # mesh and rain gages
python3 -I scripts/extract_observations.py $W/extracted data_derived
python3 -I scripts/hydraulics.py $W/decks $W/hyd                 # calibration at 80, prediction at 50 and 30
python3 -I scripts/identifiability.py $W/decks $W/sed/ident prior
python3 -I scripts/washoff.py $W/decks $W/sed/wash A_RED M_STAR K_EP F_WP
python3 -I scripts/identifiability.py $W/decks $W/sed/ident calibrated sediment_parameters.json
python3 -I scripts/make_decks.py $W/decks decks
python3 scripts/summarize.py && python3 scripts/plot.py
```

The decks in `decks/` run without any download: `clear_{30,50,80}` and
`washoff_{30,50,80}_D{1..5}` share one mesh, `street.2dm`. Copy them out of the
source tree before running. `washoff_80_D5` and `clear_80` were re-run from the
committed files and their binary output is identical to that of the scored runs.
`repro_dry_link` and `repro_fv_initial_storage` are the two minimal cases
discussed in the review.

No automated test accompanies this record.

The measured values in `data_derived/` and in the `obs`, `measured` and
unprefixed `Q_`, `S` columns of the tables are derived from Naves, Anta, Suárez and
Puertas (2019), WASHTREET, doi:10.5281/zenodo.3935914, CC-BY-4.0, resampled and
binned as stated in `provenance.yaml`.
