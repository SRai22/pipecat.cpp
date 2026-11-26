#!/bin/sh
# Collects this host's Intel OpenCL driver for docker-compose.host-driver.yml.
# Written for Ubuntu 24.04 x86-64 with `intel-opencl-icd` installed; library versions differ elsewhere.
set -e
out=${OVMS_HOST_GPU:-$HOME/.cache/ovms/host-gpu}
mkdir -p "$out/vendors"
cd /usr/lib/x86_64-linux-gnu
cp -L intel-opencl/libigdrcl.so libigdgmm.so.12 libigc.so.1 libigdfcl.so.1 libopencl-clang.so.14 \
  libLLVM-14.so.1 libLLVMSPIRVLib.so.14 libclang-cpp.so.14 libedit.so.2 libxml2.so.2 libbsd.so.0 \
  libmd.so.0 libicuuc.so.74 libicudata.so.74 "$out/"
echo /host-gpu/libigdrcl.so > "$out/vendors/host.icd"
echo "Driver copied to $out"
