#!/usr/bin/env bash
# Build COPR-ready SRPM + Fedora akmod RPMs inside a Fedora container,
# and verify end-to-end that akmodsbuild compiles the kmod cleanly for the running kernel.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(dirname "$HERE")"
KVER="${1:-$(uname -r)}"
FEDORA_VER="$(. /etc/os-release && echo "$VERSION_ID")"
BASE_IMG="gpd-kmod-builder:f${FEDORA_VER}-${KVER}"
RPM_IMG="gpd-akmod-builder:f${FEDORA_VER}-${KVER}"
VERSION="$(awk '/^Version:/ {print $2}' "$HERE/gpd-win-mini-ec-kmod.spec")"

if ! podman image exists "$RPM_IMG"; then
    if podman image exists "$BASE_IMG"; then
        FROM_IMG="$BASE_IMG"
    else
        FROM_IMG="registry.fedoraproject.org/fedora:${FEDORA_VER}"
    fi
    echo "== Building container image $RPM_IMG (from $FROM_IMG) =="
    podman build -t "$RPM_IMG" - <<EOF
FROM ${FROM_IMG}
RUN dnf -y install --setopt=install_weak_deps=False \
        rpm-build akmods kmodtool gcc make perl elfutils-libelf-devel openssl kmod \
        "kernel-devel-${KVER}" \
    && dnf clean all
EOF
fi

rm -rf "$REPO/dist"
mkdir -p "$REPO/dist"

echo "== Building SRPM and akmod RPMs for gpd-win-mini-ec-${VERSION} =="
podman run --rm \
    -v "$REPO:/repo:Z" \
    "$RPM_IMG" \
    bash -euo pipefail -c "
        VER='${VERSION}'
        KVER='${KVER}'
        TOP=/tmp/rpmbuild
        mkdir -p \$TOP/{BUILD,BUILDROOT,RPMS,SOURCES,SPECS,SRPMS}

        # Create clean source tarball
        STAGE=/tmp/gpd-win-mini-ec-\${VER}
        rm -rf \$STAGE
        mkdir -p \$STAGE/config
        cp /repo/gpd_win_mini_ec.c /repo/Makefile /repo/LICENSE /repo/README.md \$STAGE/
        cp /repo/config/* \$STAGE/config/
        tar -C /tmp -czf \$TOP/SOURCES/gpd-win-mini-ec-\${VER}.tar.gz gpd-win-mini-ec-\${VER}
        cp /repo/packaging/gpd-win-mini-ec-kmod.spec \$TOP/SPECS/

        # 1. Build SRPM + akmod RPM + kmod-common RPM
        rpmbuild --define \"_topdir \$TOP\" -ba \$TOP/SPECS/gpd-win-mini-ec-kmod.spec

        echo '== Built artifacts =='
        find \$TOP/SRPMS \$TOP/RPMS -name '*.rpm' -ls

        # 2. Verify akmodsbuild end-to-end against kernel-devel-\${KVER} (as akmods user)
        echo '== Verifying akmodsbuild for kernel '\${KVER}' =='
        SRPM=\$(ls \$TOP/SRPMS/gpd-win-mini-ec-kmod-*.src.rpm)
        mkdir -p /tmp/akmod-test
        cp \"\$SRPM\" /tmp/akmod-test/
        chown -R akmods:akmods /tmp/akmod-test
        su -s /bin/bash akmods -c \"akmodsbuild --kernels '\${KVER}' --outputdir /tmp/akmod-test /tmp/akmod-test/\$(basename \$SRPM)\"
        echo '== Verified kmod RPM built by akmodsbuild =='
        rpm -qlp /tmp/akmod-test/kmod-gpd-win-mini-ec-\${KVER}-*.rpm
        rpm -qp --requires /tmp/akmod-test/kmod-gpd-win-mini-ec-\${KVER}-*.rpm
        echo '== /etc/pki/akmods layout =='
        ls -ld /etc/pki/akmods /etc/pki/akmods/certs /etc/pki/akmods/private 2>&1 || true

        # 3. Copy publishable artifacts (SRPM + akmod + common) to /repo/dist/
        cp \$TOP/SRPMS/*.src.rpm /repo/dist/
        cp \$TOP/RPMS/x86_64/akmod-*.rpm /repo/dist/
        cp \$TOP/RPMS/noarch/*-kmod-common-*.rpm /repo/dist/
    "

echo
echo "== Artifacts ready in $REPO/dist/ =="
ls -lh "$REPO/dist/"
