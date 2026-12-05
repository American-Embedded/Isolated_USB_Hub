# KiCad nightly (10.99 / pre-11) for headless fab output.
# The board is saved in a 10.99 file format that KiCad 10.0.x cannot read,
# and the official kicad/kicad:nightly Docker tag is stale, so install the
# nightly build from KiCad's official Ubuntu PPA instead.
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends software-properties-common gpg-agent \
 && add-apt-repository -y ppa:kicad/kicad-dev-nightly && apt-get update \
 && apt-get install -y --no-install-recommends kicad-nightly \
 && rm -rf /var/lib/apt/lists/*
