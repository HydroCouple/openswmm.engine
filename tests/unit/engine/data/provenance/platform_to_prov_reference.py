"""Write the PROV-JSON that hydrocouple.platform's Provenance.to_prov() gives for a run by a
person and for a run an AI agent asked for, as references for the engine's key comparison
(platform_to_prov_human.json and platform_to_prov_agent.json beside this file).

The engine does not depend on hydrocouple.platform; these files were written once from its
source with pydantic 2 installed:

    PYTHONPATH=<hydrocouple.platform>/src python platform_to_prov_reference.py <this folder>

Regenerate them when the platform's Provenance.to_prov() changes shape.
"""
import json
import sys
from datetime import datetime, timezone

from hydrocouple_platform.contracts.jobs import Actor
from hydrocouple_platform.contracts.manifests import Provenance, RuntimeVersions

out = sys.argv[1]
sha = "0" * 64
base = dict(run_id="run_1", job_id="job_1", attempt_id="att_1", attempt_number=1,
            revision_id="rev_1", revision_manifest_sha256=sha, composition_sha256=sha,
            inputs={"model.inp": "1" * 64}, workflow="openswmm.run", workflow_version="1",
            parameters={}, threads=1,
            runtime=RuntimeVersions(platform="0", python="3", engine="6.0.0"),
            started_at=datetime(2026, 12, 18, tzinfo=timezone.utc),
            finished_at=datetime(2026, 12, 18, 0, 1, tzinfo=timezone.utc))
human = Provenance(actor=Actor(human_subject="ada"), **base)
agent = Provenance(actor=Actor(human_subject="ada", agent_session_id="s1",
                               agent_client="openswmm.mcp"), **base)
for name, record in (("human", human), ("agent", agent)):
    with open(f"{out}/platform_to_prov_{name}.json", "w", encoding="utf-8") as f:
        json.dump(record.to_prov(), f, indent=2)
        f.write("\n")
