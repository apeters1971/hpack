Name:           cern-hpack
Version:        2.0.5
Release:        1%{?dist}
Summary:        CERN Home Directory Backup Tool

License:        GPLv3
URL:            https://gitlab.cern.ch/eos/cern-home-backup
Source0:        %{url}/archive/v%{version}.tar.gz#/%{name}-%{version}.tar.gz

# Disable debug package creation
%define debug_package %{nil}

# Define whether to run tests during build
%define run_tests 0

# Define OpenSSL package names based on distribution
%if 0%{?rhel} == 8
%define openssl_pkg openssl3
%define openssl_devel_pkg openssl3-devel
%else
%define openssl_pkg openssl
%define openssl_devel_pkg openssl-devel
%endif

BuildRequires:  cmake >= 3.13
BuildRequires:  patch
BuildRequires:  gcc-c++
BuildRequires:  pkgconfig
BuildRequires:  fuse3-devel
BuildRequires:  libzip-devel
BuildRequires:  libzstd-devel
BuildRequires:  sqlite-devel
BuildRequires:  squashfs-tools
BuildRequires:  xz-devel
BuildRequires:  zlib-devel
BuildRequires:  %{openssl_devel_pkg}
BuildRequires:  golang
BuildRequires:  cryptsetup
BuildRequires:  gtest-devel
BuildRequires:  zstd
BuildRequires:  libcurl-devel
BuildRequires:  libarchive-devel
BuildRequires:  git
BuildRequires:  xrootd-client-devel
Requires:       squashfs-tools
Requires:       squashfuse
Requires:       fuse3
Requires:       libzip
Requires:       libzstd
Requires:       sqlite
Requires:       zlib
Requires:       %{openssl_pkg}
Requires:       cryptsetup
Requires:       zstd
Requires:       libcurl
Requires:       libarchive
Requires:       xrootd-client

%description
A tool for creating sparse backups of home directories with compression and 
incremental backup support. The backup consists of:
- A SquashFS image containing the directory structure and small files
- A ZIP archive storing files above a configurable minimum size
- A deletion list tracking removed files
- SQLite database storing recursive ctime values for fast incremental scans

Features include:
- Sparse file support for efficient storage
- Zstandard compression
- Incremental backup support
- Ceph directory timestamp tracking
- SQLite metadata storage
- Encrypted filesystem image support

%prep
%autosetup
# When building from a git checkout (CI/mock), populate bundled submodules.
if [ -d .git ]; then
    git submodule update --init --recursive
fi

required_bundled=(
    third_party/squashfs-tools-ng/include/simple_writer.h
    third_party/minizip-ng/CMakeLists.txt
    third_party/cpp-httplib/httplib.h
)
missing_bundled=()
for path in "${required_bundled[@]}"; do
    if [ ! -f "$path" ]; then
        missing_bundled+=("$path")
    fi
done
if [ ${#missing_bundled[@]} -gt 0 ]; then
    echo "ERROR: SRPM tarball is missing bundled submodule files:" >&2
    for path in "${missing_bundled[@]}"; do
        echo "  - $path" >&2
    done
    echo "Rebuild the SRPM from a git checkout with submodules initialized:" >&2
    echo "  git submodule update --init --recursive" >&2
    echo "  cmake .. && make srpm" >&2
    exit 1
fi

%build
mkdir -p build
cd build
%cmake \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=%{_prefix} \
    -DCMAKE_INSTALL_LIBDIR=%{_libdir} \
    -DCMAKE_INSTALL_BINDIR=%{_bindir} \
    -DBUILD_TESTING=%{run_tests} \
    ..
%cmake_build

%install
cd build
%cmake_install

%check
%if %{run_tests}
cd build
%ctest
%endif

%files
%doc README.md
%{_bindir}/hpack
%{_bindir}/hpackd
%{_bindir}/hpackctl
%{_mandir}/man1/hpackd.1*
%{_mandir}/man1/hpackctl.1*
%{_datadir}/doc/cern-hpack/hpackd.conf*.example
%{_datadir}/systemd/system/hpackd.service
%{_datadir}/systemd/system/hpackd.timer
%{_datadir}/systemd/system/hpackctl.service
%{_bindir}/hunpack
%{_bindir}/hmerge
%{_bindir}/hdup
%{_bindir}/hpurge
%{_bindir}/hmount
%{_bindir}/hfs
%{_bindir}/hcrypt
%{_bindir}/rpack
%{_bindir}/capsule
%{_bindir}/capsulefs
%{_mandir}/man1/hpack.1*
%{_mandir}/man1/hunpack.1*
%{_mandir}/man1/hmerge.1*
%{_mandir}/man1/hmount.1*
%{_mandir}/man1/hfs.1*
%{_mandir}/man1/hcrypt.1*
%{_mandir}/man1/rpack.1*
%{_mandir}/man1/capsule.1*
%{_mandir}/man1/capsulefs.1*
%{_libdir}/libziptool.a

%changelog
* Thu Dec 17 2026 CERN Build System <build@cern.ch> - 2.0.5-1
- Accept an empty archive.zip in hmerge and deduplication when every file is in SquashFS

* Tue Dec 15 2026 CERN Build System <build@cern.ch> - 2.0.4-1
- Treat a zero-length remote ZIP read as end-of-entry so hmerge can copy entries

* Tue Dec 15 2026 CERN Build System <build@cern.ch> - 2.0.3-1
- Fix ZIP merge of large entries by writing the final local-header size up front

* Mon Dec 14 2026 CERN Build System <build@cern.ch> - 2.0.2-1
- Leave the squashfs extract directory for unsquashfs to create, so hmerge and incremental restore no longer fail when it already exists

* Wed Dec 09 2026 CERN Build System <build@cern.ch> - 2.0.1-1
- Add --authz so remote root:// and xrd:// ZIP opens can send an authorization token

* Fri Jul 24 2026 CERN Build System <build@cern.ch> - 2.0.0-1
- Rename cpack to rpack to avoid conflict with CMake CPack
- Major release with Capsule archive layout and capsule/capsulefs publishing tools
- Classic unsquashfs compatibility for squashfs-tools-ng archives
- Package import, S3 object mode, and extended restore and deduplication tooling

* Fri Jul 10 2026 CERN Build System <build@cern.ch> - 1.0.0-2
- Add capsule and capsulefs tools with Capsule archive layout support
- Extend hpack --capsule to package, S3 object, and XRootD source modes

* Wed Mar 13 2024 CERN Build System <build@cern.ch> - 1.0.0-1
- Initial release
- Added support for ceph.dir.rctime attribute tracking
- Added SQLite-based metadata storage
- Improved incremental backup performance
- Added encrypted filesystem image support with hcrypt command 
