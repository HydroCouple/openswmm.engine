#!/usr/bin/env bash
# Download the WASHTREET archives (CC-BY-4.0, doi:10.5281/zenodo.3935914) into
# data_raw/ and verify them against checksums.sha256. 8_Multimedia.zip (1 GB of
# photographs and video) is not used and not fetched.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
mkdir -p "$here/data_raw"
cd "$here/data_raw"
base="https://zenodo.org/api/records/3935914/files"
for f in Readme.pdf 1_Physical_model_description.pdf 2_Rain_intensity_maps.zip \
         3_Elevation_data.zip 4_Hydraulic_tests_description.pdf 5_Hydraulic_tests.rar \
         6_Washoff_tests_description.pdf 7_Wash-off_tests.zip; do
  [ -s "$f" ] || curl -fsSL --retry 3 -o "$f" "$base/$f/content"
done
sha256sum -c "$here/checksums.sha256"
