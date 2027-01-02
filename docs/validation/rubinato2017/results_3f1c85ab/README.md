# Table 2 rows at the alpha 4 release tip (run 2027-01-01)

The two tables the unit test `tests/unit/engine/test_2d_exchange_rubinato_model.cpp`
writes, from the release build of commit `3f1c85ab` (`openswmm.engine 6.0.0-alpha.4`;
the coupling sources at that commit equal the release tip `e9f0a267` except for the
WebGPU and shallow-water kernels, which these runs do not use):

- `model_vs_table2.csv`: the 36 Table 2 rows with the manhole as a `JUNCTION`, 0.5 s
  routing step, `WEIR_ORIFICE` law, plus the 15 S1 rows under the legacy `ORIFICE` law
  (`RubinatoModel.Table2SteadyRows`).
- `shaft_vs_table2.csv`: the same 36 rows with the manhole as a physical `STORAGE`
  shaft (`RubinatoModel.PhysicalShaftSensitivity`), with the long-window and
  minute-window rates and the steadiness flag.

Command, from an empty folder (the test writes `rubinato2017_model_out/` under the
working directory):

```
<build>/bin/Release/test_engine_2d_exchange_rubinato_model \
    --gtest_filter='*Table2*:*Shaft*'
```

Ratios of computed to measured exchange in the shaft table at 0.5 s: S1 1.08 to 1.19,
S2 0.60 to 0.65, S3 0.90 to 0.95, S4 1.01 to 1.09. The S3 and S4 rows at this step were
limited by the `COUPLING_EQUALIZE` cap, not set by the exchange law (see the package
README). The tables after the storage-node cap fix, and the five rows the reviewer
named with the cap on, off and at a 0.1 s step before and after it, are in
`../results_2027-01-01_storage_cap/`.
