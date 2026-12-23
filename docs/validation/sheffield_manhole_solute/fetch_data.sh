#!/usr/bin/env bash
# Download the open data and paper of Beg et al. (2020) (CC-BY-4.0, Zenodo record
# 4021873) into data_raw/ and verify them against checksums.sha256.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$here/data_raw"
base="https://zenodo.org/api/records/4021873/files"
paper="CFD%20Modelling%20of%20the%20Transport%20of%20Soluble%20Pollutants%20from%20Sewer%20Networks%20to%20Surface%20Flows%20during%20Urban%20Flood%20Events%20-%20WATER.pdf"
[ -s OpenAccess_published_Water.xlsx ] || \
  curl -fsSL --retry 3 -o OpenAccess_published_Water.xlsx "$base/OpenAccess_published_Water.xlsx/content"
[ -s beg2020_water.pdf ] || curl -fsSL --retry 3 -o beg2020_water.pdf "$base/$paper/content"
sha256sum -c "$here/checksums.sha256"
