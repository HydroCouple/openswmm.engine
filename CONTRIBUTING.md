# Contributing to openswmm.engine

Thank you for your interest in contributing to **openswmm.engine**! This document outlines the governance model, contribution workflow, and standards that keep the project healthy, reproducible, and scientifically rigorous. Please read it carefully before opening an issue, submitting a pull request, or proposing a major change.

---

## Table of Contents

1. [Community Governance](#1-community-governance)
2. [Repository & Technical Management](#2-repository--technical-management)
3. [Succession & Delegation](#3-succession--delegation)
4. [Licensing, Intellectual Property & CLA](#4-licensing-intellectual-property--cla)
5. [Attribution and Authorship](#5-attribution-and-authorship)
6. [How to Cite openswmm.engine](#6-how-to-cite-openswmmengine)
7. [Versioning Strategy](#7-versioning-strategy)
8. [Deprecation & Backward Compatibility Policy](#8-deprecation--backward-compatibility-policy)
9. [Branching Model](#9-branching-model)
10. [Bug Fixes & Small Improvements](#10-bug-fixes--small-improvements)
11. [Pull Request Process](#11-pull-request-process)
12. [Continuous Integration & Automated Testing](#12-continuous-integration--automated-testing)
13. [Issue Reporting](#13-issue-reporting)
14. [Review Timeline Expectations](#14-review-timeline-expectations)
15. [Major Project Formulation Changes](#15-major-project-formulation-changes)
16. [Conflict of Interest in Reviews](#16-conflict-of-interest-in-reviews)
17. [Regression & Validation Testing](#17-regression--validation-testing)
18. [Documentation Standards](#18-documentation-standards)
19. [Dependency Evaluation Policy](#19-dependency-evaluation-policy)
20. [Security Vulnerability Reporting](#20-security-vulnerability-reporting)
21. [Roadmap & Prioritization](#21-roadmap--prioritization)
22. [Code of Conduct](#22-code-of-conduct)

---

## 1. Community Governance

openswmm.engine is a community-driven open source project. All contributors are welcome regardless of affiliation, background, or experience level. The community operates on a model of open discussion, merit-based evaluation, and transparent decision-making. Key decisions affecting the project direction are made openly on GitHub, and all community members are encouraged to participate.

---

## 2. Repository & Technical Management

**Repository and technical management is the responsibility of the Technical Manager (currently [@cbuahin](https://github.com/cbuahin)).**

The Technical Manager is responsible for:

- Maintaining the integrity and health of the `main`, `develop`, and `experimental` branches.
- Setting and enforcing coding standards, testing requirements, and documentation guidelines.
- Triaging issues and pull requests in a timely manner.
- Making final decisions on merges, releases, and branch management.
- Coordinating with the community on roadmap items and governance questions.

Community members who wish to take on elevated responsibilities (e.g., becoming a recurring reviewer or branch maintainer) may express interest by opening a discussion on GitHub.

---

## 3. Succession & Delegation

The Technical Manager role is a single point of authority, which must be protected against absence or unavailability.

- In the event the Technical Manager is unavailable for an extended period (e.g., travel, illness, or leave), they may designate a **Temporary Delegate** with equivalent merge and release authority. The delegation will be announced publicly in GitHub Discussions.
- If the Technical Manager steps down permanently, the outgoing manager will nominate a successor from the active contributor community. The nomination is subject to a community feedback period of at least two weeks before taking effect.
- In the absence of a named delegate and in urgent situations (e.g., a critical security fix), any two senior community reviewers may jointly approve and merge a patch to `main`, with a written rationale posted to GitHub Discussions immediately afterward.

---

## 4. Licensing, Intellectual Property & CLA

openswmm.engine is released under the **Apache License, Version 2.0**. Attribution requirements are recorded in [NOTICE](./NOTICE), which also documents the USEPA SWMM material that resides in the public domain under 17 USC § 105.

All contributors must sign the project **Contributor License Agreement (CLA)** before their pull request can be merged. The CLA is detailed in [CLA.md](./CLA.md). Key points:

- **You retain your copyright.** The CLA grants a license; it does not transfer ownership.
- **Broad license grant.** You grant the Technical Manager a perpetual, irrevocable license to use, distribute, and **relicense** your contribution (e.g., for future dual open-source/commercial licensing).
- **Patent grant.** You grant a royalty-free patent license covering patents necessarily infringed by your contribution.
- **Representation of authority.** You confirm you have the right to submit the contribution and that it contains no unlicensed third-party material.
- **Corporate contributors** must additionally submit a Corporate CLA (CCLA) — see [CLA.md §6](./CLA.md#6-corporate-contributors).

### Signing the CLA

The project uses [CLA Assistant](https://cla-assistant.io). When you open your first pull request, a bot will post a comment with a signing link. You may also sign manually by posting the following comment on your PR:

> I have read the CLA Document and I hereby sign the CLA.

Once signed, the CLA covers all future contributions. You do not need to sign again.

If your contribution includes third-party code or data, you are responsible for ensuring that the third-party license is compatible with the Apache License, Version 2.0 and that proper attribution is added to [NOTICE](./NOTICE).

The full license text is available in [LICENSE](./LICENSE), and required attribution notices in [NOTICE](./NOTICE).

---

## 5. Attribution and Authorship

### AUTHORS.md

[AUTHORS.md](./AUTHORS.md) lists everyone whose work has been merged into openswmm.engine, and acknowledges the EPA SWMM work it builds on. It is the attribution that Section 7 of the [CLA](./CLA.md) refers to.

- **It is generated, not edited.** At each release, the release manager regenerates its lists with the recognition bot (`python -m recognition authors`, in [HydroCouple/community-recognition](https://github.com/HydroCouple/community-recognition)). Please don't add yourself to it in your pull request: your merged pull request puts you there.
- **People are listed by GitHub username.** A contributor is the author or a co-author of a merged pull request that is part of the release. No email addresses are recorded.
- **Co-authors are credited through their commits.** If you adapt someone else's patch, or commit work another person did, end the commit message with a `Co-authored-by: Name <address>` line for them, using an address linked to their GitHub account (their `users.noreply.github.com` address keeps their personal address private). Like any contributor, they need a signed CLA.
- **Roles** (Technical Leader and Director, Chief Scientist, Maintainers) come from [ROSTER.md](./ROSTER.md). [authors.toml](./authors.toml) records credit for earlier work merged under someone else's commit or outside a pull request.
- **No one is removed** from AUTHORS.md on leaving the project or a role.
- **Missing or wrong?** Open an issue, or contact the Technical Manager.

Contributions that aren't commits, such as bug reports, reviews, verification cases, tutorials and discussions, are celebrated with [HydroCouple badges](./BADGES.md) in the [contributors table](https://github.com/HydroCouple/community-recognition/blob/main/CONTRIBUTORS.md). If you file an issue for someone else, put `Reported by: @their-handle` on its own line in the issue, so its badges go to them.

### Publications and authorship

Authorship of a paper about openswmm.engine is decided for that paper, using the criteria below, which follow the ICMJE recommendations and the CRediT contributor-role taxonomy. Being listed in AUTHORS.md, holding a badge or holding a role is neither required nor enough.

An author meets all four:

1. Made a substantial contribution to what the paper reports: designed or implemented a formulation, feature or subsystem the paper describes; built verification or benchmark work the paper presents; or produced findings that changed the engine in ways the paper reports.
2. Drafted the manuscript or revised it critically.
3. Approved the submitted version.
4. Agrees to be accountable for their part of the work.

On their own, reporting issues, reviewing pull requests, a small or build fix, maintaining the project, and funding or supervision don't meet the first criterion. People who helped in these ways are thanked by name in the Acknowledgments, with their permission.

Once a paper's scope is set, the corresponding author lists everyone whose work falls within it, from the commit and issue record, and invites them. Invitees who take part in the writing and approve the manuscript are authors. The invitation states the rule for author order and names a person who is not an author of the paper to hear any question or disagreement about authorship. The paper carries a CRediT statement. Use of AI tools is disclosed in the paper; AI tools are never authors.

---

## 6. How to Cite openswmm.engine

If you use openswmm.engine in published research, teaching materials, or engineering reports, please cite the software to give appropriate credit and help others discover the project.

### Recommended Citation Format

Until a formal publication is available, please cite the version you used, as [CITATION.cff](./CITATION.cff) describes. GitHub's **Cite this repository** button gives the same citation in APA and BibTeX:

```
Buahin, C., & Wiesner-Friedman, C. (2026). Open-Source SWMM6: The Next Generation Stormwater Management Model (Version X.Y.Z) [Computer software]. https://github.com/HydroCouple/openswmm.engine
```

### DOI & Archival

Each stable release of openswmm.engine is archived and assigned a **DOI via [Zenodo](https://zenodo.org)**. The DOI for each release is listed in the [GitHub Releases](../../releases) page and in the repository badge. When citing a specific version, use the version-specific DOI so that your reference is reproducible.

### Publications

If a peer-reviewed publication describing the software or a specific formulation becomes available, it will be listed here and should be preferred over the repository citation. Authors of accepted publications describing openswmm.engine contributions are encouraged to notify the Technical Manager so the reference can be added.

---

## 7. Versioning Strategy

openswmm.engine follows **Semantic Versioning (SemVer)** as defined at [semver.org](https://semver.org), with formal pre-release trajectories during testing periods.

### Version Format

```
MAJOR.MINOR.PATCH[-PRERELEASE]
```

| Component | When to increment |
|-----------|-------------------|
| `MAJOR`   | Incompatible API or formulation changes; fundamental engine restructuring |
| `MINOR`   | New features or model components added in a backward-compatible manner |
| `PATCH`   | Backward-compatible bug fixes, documentation updates, or performance improvements |

### Pre-Release Trajectories

During active release testing periods, the following pre-release labels are used in sequence:

| Stage              | Label example     | Purpose                                                                      |
|--------------------|-------------------|------------------------------------------------------------------------------|
| Alpha              | `1.2.0-alpha.1`   | Early feature-complete builds, internal or limited testing; may be unstable  |
| Beta               | `1.2.0-beta.1`    | Feature-frozen; broader community testing; known issues may exist            |
| Release Candidate  | `1.2.0-rc.1`      | Final candidate for release; only critical bug fixes accepted                |
| Stable             | `1.2.0`           | Fully validated, production-ready release                                    |

Pre-release builds are tagged in Git and published to the appropriate distribution channel with clear labels to prevent unintended use in production workflows.

---

## 8. Deprecation & Backward Compatibility Policy

openswmm.engine is committed to giving users adequate notice before breaking changes are introduced.

### Deprecation Process

1. **Announcement** — A feature, API, or behavior to be removed is first marked as deprecated in the release notes and in code (via comments or compiler warnings, as applicable). The deprecation announcement will state the planned removal version.
2. **Minimum notice period** — Deprecated items will not be removed for at least **one full minor version cycle** following the deprecation announcement. For widely-used public APIs, a minimum of **one major version cycle** is preferred.
3. **Removal** — Deprecated items are removed in a `MAJOR` version bump, never in a `MINOR` or `PATCH` release.

### Backward Compatibility Commitment

- `PATCH` releases are guaranteed to be fully backward-compatible.
- `MINOR` releases are backward-compatible for all stable public APIs.
- `MAJOR` releases may introduce breaking changes, which will be documented in a migration guide published alongside the release.

Experimental APIs (clearly marked as such) carry no backward compatibility guarantee and may change or be removed in any release.

---

## 9. Branching Model

| Branch                    | Purpose                                                                                    |
|---------------------------|--------------------------------------------------------------------------------------------|
| `main`                    | Stable, production-ready code. Only receives merges from release candidates.              |
| `develop`                     | Integration branch for ongoing development. All feature and bug-fix branches target here. |
| `experimental/<name>`     | Sandboxed branches for exploratory or major formulation changes. See Section 15.          |
| `bugfix/<issue-id>-desc`  | Short-lived branches forked from `develop` to address specific bug reports.                   |
| `feature/<name>`          | Short-lived branches for minor feature additions, forked from `develop`.                       |
| `release/<version>`       | Release preparation branches (alpha → beta → rc) cut from `develop`.                          |

---

## 10. Bug Fixes & Small Improvements

For small, well-scoped bug fixes and minor improvements, follow this workflow:

1. **Open or reference an issue.** Verify the bug is reproducible and link the relevant issue number in all subsequent commits and pull requests.
2. **Fork the `develop` branch.** Name your branch `bugfix/<issue-id>-short-description` (e.g., `bugfix/42-overflow-in-routing`).
3. **Write a failing unit test first.** The test must demonstrate the defect before the fix is applied.
4. **Implement the minimal fix.** Touch only the code necessary to resolve the issue. Do not refactor adjacent code.
5. **Ensure all regression tests pass.** If a regression test fails as a result of your change, you must either:
   - Fix the regression, **or**
   - Provide a written, technically justified explanation for why the regression failure is acceptable (included in the pull request description).
6. **Submit a pull request** against `develop` following the process described in Section 11.

---

## 11. Pull Request Process

All contributions enter the codebase through a pull request (PR). PRs must satisfy the following requirements before they can be merged:

### Required Approvals

Every PR requires **all three** of the following approvals:

| Reviewer               | Role                                                                                 |
|------------------------|--------------------------------------------------------------------------------------|
| **Technical Manager**  | [@cbuahin](https://github.com/cbuahin) (current Technical Manager) — final authority on code quality, architecture, and correctness       |
| **AI Copilot Review**  | Automated AI-assisted review for style, logic, and common error patterns             |
| **Community Reviewer** | At least one community contributor **other than the PR author** must approve         |

Self-approvals are not permitted. The PR author may not count toward the community reviewer requirement.

### PR Checklist

Before requesting review, confirm that your PR:

- [ ] Targets the correct branch (`develop` for bug fixes and features; see Section 15 for experimental work)
- [ ] CLA signed — first-time contributors must sign the [CLA](./CLA.md) before the PR can be merged
- [ ] Includes a clear description of what was changed and why
- [ ] References any related issues (e.g., `Closes #42`)
- [ ] Includes new or updated unit tests covering the change
- [ ] All existing regression tests pass (or failures are documented and justified)
- [ ] CI pipeline passes (see Section 12)
- [ ] Documentation has been updated where applicable (Doxygen comments, README, etc.)
- [ ] Anyone whose work is in the PR but who isn't a commit author is credited with a `Co-authored-by` line (Section 5); `AUTHORS.md` itself is regenerated at release, so don't edit it
- [ ] If the PR adds, changes or removes a public C function, struct or enum, the API change checklist below is complete

### API Change Checklist

The public C API (`include/openswmm/engine/*.h`) is consumed by the Python bindings in this repository and, through them, by the WebAssembly package (`openswmm.engine.wasm`), the MCP server (`openswmm.mcp`) and gymnasium. A new C function lands with its Python binding in the same PR: a C function without one fails the `contracts` job and every wheel job. For each new or changed function:

1. **Header.** Declare it with `SWMM_ENGINE_API` and a Doxygen comment (Section 18). The catalog reads the `@brief` as the description, the units from the parameter text (for example "project flow units") and the lifecycle states from the engine parameter, for example `@param[in] engine Engine handle (OPENED or RUNNING state).`
2. **Cython declaration.** Declare it in the module's `.pxd` (or the `.pyx` extern block). A function deliberately left unbound goes in `KNOWN_UNBOUND` in `python/scripts/api_drift_audit.py`, with the reason.
3. **Binding and stub.** Wrap it in the `.pyx` and give the Python member a typed signature in the matching `.pyi`. Every stub member must be implemented.
4. **Enums.** A new `typedef enum SWMM_*` needs its `IntEnum` mirror in `python/openswmm/engine/_enums.py` and `_enums.pyi`.
5. **Catalog.** Regenerate `python/openswmm/engine/catalog.json` with `python python/scripts/gen_catalog.py`. A new public class must be reachable (a root or a property in `python/scripts/catalog_overrides.json`) or listed under `exclude_classes`. Review the effect of each new method that no rule derives and record it under `effects` (`read`, `write`, `structural` or `file`). A renamed or removed path needs a `renamed` or `removed` entry and a higher `revision`; the generator refuses a silent rename.
6. **Structs passed by pointer.** A new `SWMM_*` struct that crosses the API by pointer must be added to `STRUCTS_OF_INTEREST` in `openswmm.engine.wasm/tools/gen_bindings.py`, so its layout is checked there. Say so in the PR description.
7. **Tests.** A C++ unit test under `tests/unit/` and a Python test under `python/tests/`.
8. **Changelog.** An entry under `[Unreleased]` in `CHANGELOG.md`.
9. **Run the contract checks.** `python python/scripts/check_all.py` runs every check of the `contracts` job (the API reachability audit, catalog freshness and effect review, engine feature gaps, the stub surface and the contract tests). CI runs the same script. No compiled engine is needed, only `pytest`.
10. **Downstream.** The `downstream` job runs the MCP, gymnasium and platform contract tests against bindings built from the PR. It also checks the WebAssembly package's `dev` branch against the PR's headers; that check is advisory, and when it fails the PR should say that the WebAssembly raw layer needs a re-sync. The MCP server reaches new catalog members without code changes, but its deny lists and docs may need an update.

### Merge Policy

- Merges into `main` are performed exclusively by the Technical Manager at release time.
- Squash merging is preferred for `bugfix` and `feature` branches to keep the `develop` history clean.
- Merge commits are used when integrating `develop` into a `release` branch to preserve the full history.

---

## 12. Continuous Integration & Automated Testing

All pull requests are automatically tested via the project's CI pipeline (GitHub Actions) before human review begins. A failing CI pipeline will block merge regardless of approvals.

The CI pipeline runs on every push to a PR branch and includes:

| Stage                      | Description                                                                                   |
|----------------------------|-----------------------------------------------------------------------------------------------|
| **Build**                  | Compiles the engine and test suite across all supported platforms (Linux, macOS, Windows)     |
| **Unit Tests**             | Runs the full unit test suite; any failure blocks the PR                                      |
| **Regression Tests**       | Runs the analytical benchmark suite; deviations outside tolerance thresholds block the PR     |
| **Static Analysis**        | Runs a linter and static analyzer (e.g., `clang-tidy`) to catch common errors                |
| **Documentation Build**    | Verifies that Doxygen documentation builds without errors or warnings                         |

Contributors are expected to run the test suite locally before opening a PR to minimize unnecessary CI failures. Instructions for running tests locally are in the [README](./README.md).

---

## 13. Issue Reporting

### Bug Reports

Use the **Bug Report** issue template on GitHub. A complete bug report must include:

- A clear, descriptive title.
- The version of openswmm.engine affected (e.g., `1.2.0-beta.1`).
- The operating system and compiler version.
- A minimal reproducible example — the smallest input file or code snippet that demonstrates the problem.
- Observed vs. expected behavior, including any relevant output or error messages.

Incomplete bug reports may be closed or deprioritized pending clarification.

### Feature Requests & Ideas

Use the **Feature Request** issue template for small, well-scoped additions. For proposals that would change the core physical or mathematical formulation, use the GitHub Discussions **Ideas** section instead (see Section 15).

### Issue Triage

The Technical Manager or a designated reviewer will triage new issues within **two weeks** of submission, assigning labels (e.g., `bug`, `enhancement`, `needs-clarification`, `wontfix`) and priority. Contributors are encouraged to comment on existing issues before opening duplicates.

---

## 14. Review Timeline Expectations

openswmm.engine is maintained by volunteers. The following timelines are targets, not guarantees, but the Technical Manager is committed to keeping them:

| Action                                    | Target Timeline          |
|-------------------------------------------|--------------------------|
| Initial issue triage                      | Within 2 weeks           |
| First review response on a PR             | Within 3 weeks           |
| Follow-up review after requested changes  | Within 2 weeks           |
| Major formulation discussion response     | Within 4 weeks           |

If you have not received a response within the stated window, you are welcome to post a polite follow-up comment on the issue or PR. PRs that become stale (no activity for 60 days) may be closed with a note that they can be reopened when the contributor is ready to continue.

---

## 15. Major Project Formulation Changes

Changes that affect the core physical or mathematical formulation of the engine — including new process models, numerical schemes, or significant algorithmic restructuring — follow a more rigorous governance process to protect the scientific integrity of the project.

### Step 1 — Open a Community Discussion

Start a new thread in the **Ideas** section of the GitHub Discussions tab. Your proposal should describe:

- The scientific or engineering motivation for the change.
- The anticipated impact on existing functionality and results.
- Any known limitations, tradeoffs, or open questions.
- References to relevant literature or prior implementations.

### Step 2 — Community Feedback

Allow a minimum of **four weeks** for community members to respond. The Technical Manager will facilitate the discussion and summarize the consensus or key points of disagreement. A proposal may be:

- **Accepted for prototyping** — community finds sufficient merit to proceed.
- **Revised** — further refinement is needed before prototyping.
- **Deferred** — not a current priority; may be revisited in a future release cycle.
- **Declined** — not aligned with the project scope or scientifically unsound.

### Step 3 — Experimental Branch Implementation

Accepted proposals are implemented in a dedicated `experimental/<name>` branch. Requirements for this phase:

- Rigorous **unit tests** covering the new formulation's behavior across the expected parameter space.
- **Regression tests** as described in Section 17.
- Code must compile cleanly and not break the existing test suite on the `develop` branch.
- Implementation notes and algorithm descriptions must be maintained in Doxygen-compatible documentation.

### Step 4 — Peer Review (Strongly Encouraged)

Where the improvement represents a meaningful scientific advance, contributors are strongly encouraged to submit a **peer-reviewed publication** describing the formulation, validation methodology, and results. Publication is not a hard requirement, but it significantly strengthens the case for incorporation into the core engine and signals readiness for production use. The Technical Manager can advise on suitable journals or conferences.

### Step 5 — Regression & Validation Testing

See Section 17 for full details. At minimum, the experimental implementation must demonstrate:

- Correctness against problems with known analytical solutions.
- Agreement within acceptable tolerance with the legacy engine and previous versions on benchmark problems.
- No unacceptable degradation in computational performance or numerical stability.

### Step 6 — Documentation & References

Before a major formulation change can be merged into `develop`, the following documentation must be complete:

- **Doxygen comments** on all new and modified public APIs, structs, and functions.
- **Inline citations** linking to peer-reviewed references where the formulation is derived from published work.
- Updated user-facing documentation (e.g., README sections, wiki pages) describing the new capability and how to invoke it.
- A changelog entry summarizing the change for the next release notes.

---

## 16. Conflict of Interest in Reviews

Scientific software reviews can intersect with contributors' professional interests. To protect the integrity of the review process:

- A reviewer who has a competing or closely related implementation, active publication, or financial interest in the outcome of a review **must disclose this conflict** before participating in the review.
- A conflicted reviewer may participate in discussion but **may not serve as one of the three required approvers** for that PR.
- The Technical Manager makes the final determination on whether a disclosed conflict disqualifies a reviewer on a case-by-case basis.
- Undisclosed conflicts of interest, if discovered after a merge, may trigger a re-review of the affected contribution.

---

## 17. Regression & Validation Testing

Validation testing is a cornerstone of scientific software development. openswmm.engine uses two complementary regression testing modes:

### Mode 1 — Analytical Benchmarks

Test cases are constructed for which a closed-form or exact analytical solution exists. The engine output must agree with the analytical solution within a specified tolerance (defined per test case). These tests verify the mathematical correctness of the implementation independent of any reference implementation.

Examples include: mass balance checks, steady-state flow solutions, unit hydrograph convolutions, and simplified routing scenarios with exact solutions.

### Mode 2 — Legacy & Version Comparison Benchmarks

A suite of reference problems is maintained that have been previously executed with:

- The **legacy engine** (EPA SWMM or equivalent predecessor), and/or
- A **prior stable release** of openswmm.engine.

New implementations must reproduce reference outputs within acceptable tolerance bounds. Deviations must be documented and scientifically justified — they may be acceptable if the new formulation is demonstrably more correct, but the deviation must be explicit and reviewed.

### Benchmarking Criteria

All benchmarks are evaluated across three dimensions:

| Criterion                      | Description                                                                                      |
|--------------------------------|--------------------------------------------------------------------------------------------------|
| **Stability**                  | The solver must not exhibit divergence, oscillation, or blow-up under standard test conditions   |
| **Conservativeness**           | Mass, volume, or energy conservation must be maintained within defined tolerances                |
| **Computational Performance**  | Runtime must not degrade unacceptably relative to the previous version for equivalent problem sizes |

Performance benchmarks are run on a reference hardware configuration documented in the test suite. Significant regressions in performance require justification and, where possible, mitigation.

---

## 18. Documentation Standards

openswmm.engine uses **Doxygen** for API documentation. All public-facing code elements (functions, classes, structs, enumerations, and their members) must include Doxygen-compatible documentation comments.

Minimum documentation per element:

- `@brief` — one-line summary.
- `@param` — description of each parameter including units where applicable.
- `@return` — description of the return value.
- `@note` / `@warning` — any important behavioral caveats.
- `@ref` or `@cite` — citation of the relevant literature where the implementation follows a published formulation.

Documentation is reviewed as part of the pull request process. PRs with undocumented public APIs will not be approved.

---

## 19. Dependency Evaluation Policy

Adding a third-party dependency increases the maintenance burden and risk surface of the project. All proposed new dependencies must be evaluated against the following criteria before inclusion:

| Criterion                | Requirement                                                                                      |
|--------------------------|--------------------------------------------------------------------------------------------------|
| **License compatibility**| The dependency's license must be compatible with the Apache License, Version 2.0 (e.g., Apache-2.0, MIT, BSD). Copyleft licenses such as GPL, and licenses incompatible with Apache-2.0 such as GPLv2-only, are not permitted. |
| **Maintenance status**   | The dependency must be actively maintained with a responsive upstream community.                 |
| **Stability**            | The dependency must have a stable, versioned API. Unpinned or volatile dependencies are not acceptable. |
| **Binary footprint**     | Dependencies that substantially increase compiled binary size must be justified by proportional benefit. |
| **Platform support**     | The dependency must support all officially targeted platforms (Linux, macOS, Windows).           |

Proposals to add a new dependency should be raised in a GitHub Discussion or issue before implementation. Optional or experimental dependencies that are not required for the core build may be included under a feature flag, with lower scrutiny, provided they meet the license requirement.

---

## 20. Security Vulnerability Reporting

**Do not report security vulnerabilities through public GitHub issues.**

If you discover a potential security vulnerability in openswmm.engine, please report it privately so that a fix can be prepared before the issue is publicly disclosed:

- **GitHub Private Advisory:** Use the [Security Advisories](../../security/advisories) tab to submit a draft advisory directly on GitHub. Tag [@cbuahin](https://github.com/cbuahin) (current Technical Manager) in the advisory.

Please include in your report:

- A description of the vulnerability and its potential impact.
- Steps to reproduce, including any relevant input files or code.
- The version(s) of openswmm.engine affected.
- Any known mitigations or workarounds.

The Technical Manager will acknowledge receipt within **five business days** and work with you on a coordinated disclosure timeline. Credit for responsibly disclosed vulnerabilities will be given in the release notes and security advisory, unless the reporter prefers to remain anonymous.

---

## 21. Roadmap & Prioritization

The project maintains a public roadmap that communicates the planned direction of openswmm.engine across upcoming releases. The roadmap is updated by the Technical Manager and is available in [ROADMAP.md](./ROADMAP.md).

The roadmap includes:

- Features and formulation improvements targeted for upcoming `MINOR` and `MAJOR` releases.
- Known issues and technical debt items scheduled for resolution.
- Research directions under exploration in `experimental` branches.
- Items that have been explicitly deferred or declined, along with the rationale.

The roadmap is a living document and is updated at each release and after significant community discussions. Contributors are encouraged to align their proposals with roadmap priorities to maximize the likelihood of acceptance. Proposals that fall outside the current roadmap scope are still welcome and will be evaluated on merit, but may be deferred to a future cycle.

Community members who wish to influence roadmap priorities should participate in the GitHub Discussions **Ideas** section. The Technical Manager reviews discussion threads when updating the roadmap and will reference specific threads in roadmap entries where community input shaped a decision.

---

## 22. Code of Conduct

openswmm.engine is committed to providing a welcoming, respectful, and inclusive environment for all contributors. All participants are expected to:

- Engage constructively and professionally in all project spaces (issues, pull requests, discussions).
- Respect differing viewpoints and scientific perspectives.
- Accept constructive criticism of their contributions in good faith.
- Prioritize the long-term health of the project over individual preferences.

Harassment, personal attacks, or exclusionary behavior of any kind will not be tolerated. Violations may be reported to the Technical Manager at @cbuahin. Reported incidents will be reviewed and addressed promptly and confidentially.

---

*This document is maintained by the Technical Manager of openswmm.engine (currently [@cbuahin](https://github.com/cbuahin)). Last updated: May 2026.*
