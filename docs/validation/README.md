# Validation cases

Each folder holds what is needed to reproduce one comparison of the engine
against measurements, an analytical solution or a finer reference solution:

- a `README.md` naming the engine commit the results were made with (or the
  commit whose relevant sources are identical to it, stated as such), the
  program used and the command that produced the results;
- the decks that were run, or the script that generates them;
- the script that runs them and reduces the output;
- the results the manuals quote (CSV, and a Markdown table where a manual
  reproduces one).

Figures are generated from the results, not drawn by hand. Large run outputs
(HDF5 fields, binary output files) stay out of the repository; the case's
README says where they were kept and how to regenerate them.

| Folder | Comparison | Quoted in |
|---|---|---|
| `rubinato2017/` | Rubinato et al. (2017) sewer-surface exchange: the steady Table 2 rows and synthetic unsteady events | hydraulics reference Chapter 9 and its comparison page |
| `gw_closed_form/` | `CLOSURE CLOSED_FORM` and the default 8-layer `SIGMA` column against a 32-layer column: a table rising under a 2 m column at rest, by soil law and saturated conductivity | hydrology reference Chapter 9 §9.3; release notes, known issues |
| `dynamic_slot_depressurization/` | Routing continuity of a pipe pressurised by a one-hour pulse and depressurised, under each `SURCHARGE_METHOD` and by `DYNAMIC_SLOT` decay time, before and after the residual slot area was kept (issue #490) | hydraulics reference Chapter 3 §3.3.9; release notes; CHANGELOG |

Contributed cases follow the same layout: one folder per case, named for the
source or the question it answers, with a README that states the engine
commit and the command that produced the results.
