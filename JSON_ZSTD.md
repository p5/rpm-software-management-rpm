# JSON-ZSTD rpmdb Backend

A new rpmdb backend optimized for container layer efficiency, storing each package as a separate zstd-compressed JSON file.

## Motivation

Traditional rpmdb backends (SQLite, BerkeleyDB) store all package data in a single database file. When building container images, each package installation or removal modifies this single file, causing the entire database to be stored in each layer. This leads to:

- **Layer bloat**: Each layer contains a full copy of the rpmdb
- **Poor deduplication**: Container storage backends cannot deduplicate across layers
- **Increased image sizes**: Multi-stage builds accumulate redundant database copies

The JSON-ZSTD backend addresses this by storing each package in its own file. When a package is installed or removed, only that specific file changes, enabling:

- **Better layer efficiency**: Only changed packages appear in new layers
- **Improved deduplication**: Unchanged packages can be deduplicated
- **Smaller container images**: Particularly for images with many layers

## Design

### Directory Structure

```text
/var/lib/rpm/jsonzstd/
├── manifest.json.zstd    # Tracks installed packages and next hdrNum
├── 00000001.json.zstd    # Package 1 header blob
├── 00000002.json.zstd    # Package 2 header blob
└── ...
```

### File Formats

**Manifest (`manifest.json.zstd`):**

```json
{
  "version": 1,
  "nextHdrNum": 42,
  "packages": [1, 2, 5, 7, 12]
}
```

**Package file (`00000001.json.zstd`):**

```json
{
  "version": 1,
  "hdrNum": 1,
  "blob": "<base64-encoded RPM header blob>"
}
```

### Index Strategy

Secondary indexes (Name, Basenames, Providename, etc.) are rebuilt in-memory when the database opens by scanning all package files and extracting index data from the headers. This trades startup time for simpler file management and better layer efficiency.

## Implementation Files

| File | Description |
|------|-------------|
| `lib/backend/jsonzstd.cc` | Main backend implementation |
| `lib/backend/dbi.hh` | Backend extern declaration |
| `lib/backend/dbi.cc` | Backend registration |
| `lib/CMakeLists.txt` | Conditional compilation |
| `CMakeLists.txt` | ENABLE_JSONZSTD option |
| `config.h.in` | ENABLE_JSONZSTD define |
| `tests/Dockerfile.jsonzstd` | Container build/test configuration |

## Building

### Prerequisites

- CMake 3.18+
- libzstd development headers (already required by `WITH_ZSTD`)
- Standard RPM build dependencies

### Build Commands

```bash
mkdir build && cd build
cmake .. \
    -DENABLE_JSONZSTD=ON \
    -DWITH_ZSTD=ON \
    # ... other options
make -j$(nproc)
```

### Container Build

```bash
cd /path/to/rpm
podman build -t rpm-jsonzstd -f tests/Dockerfile.jsonzstd .
```

## Configuration

To use the JSON-ZSTD backend, set the `%_db_backend` macro:

```bash
# System-wide
echo '%_db_backend jsonzstd' >> /etc/rpm/macros

# Per-user
echo '%_db_backend jsonzstd' >> ~/.rpmmacros

# Command-line
rpm --define '%_db_backend jsonzstd' ...
```

## Testing

### Using the Dockerfile

The provided Dockerfile builds RPM with the JSON-ZSTD backend enabled and sets it as the default.

**Build the container:**

```bash
podman build -t rpm-jsonzstd -f tests/Dockerfile.jsonzstd .
```

**Run quick verification (default, no special permissions needed):**

```bash
podman run --rm rpm-jsonzstd
```

This runs a quick verification that tests init, install, query, and remove operations with the jsonzstd backend.

**Run the full test suite (requires privileged mode):**

```bash
# The --privileged flag is required because the test suite uses
# bubblewrap (bwrap) for isolation, which requires namespace permissions.
podman run --rm --privileged rpm-jsonzstd /bin/bash -c \
    'rm -f /usr/bin/rpmtests && make check'
```

**Interactive testing:**

```bash
podman run --rm -it --privileged rpm-jsonzstd /bin/bash
```

**Testing with dnf (system database):**

The test container has `RPM_CONFIGDIR=/srv/build` which is for the test suite.
To test with dnf and the system database, override it:

```bash
podman run --rm -it -e RPM_CONFIGDIR=/usr/local/lib/rpm rpm-jsonzstd /bin/bash

# Inside the container:
# Convert system database to jsonzstd
rpm --rebuilddb
rm -f /var/lib/rpm/rpmdb.sqlite*

# Verify it works (no --dbpath needed)
rpm -qa | head -5

# Now use dnf
dnf --releasever=43 install -y jq
```

> **Note**: The RPM test suite uses bubblewrap with overlayfs for isolation,
> which does not work correctly in container environments even with `--privileged`.
> The same tests fail with both sqlite and jsonzstd backends - this is a test
> infrastructure limitation, not a backend issue. Use the **Manual Validation**
> section below to verify the backend works, or run the test suite on bare metal.

### Manual Validation

Once inside the container (or on a system with the jsonzstd backend built):

```bash
# 1. Verify backend is available
rpm --showrc 2>&1 | grep -i backend
# Expected output includes: jsonzstd

# 2. Set the backend
echo '%_db_backend jsonzstd' >> /etc/rpm/macros

# 3. Initialize a test database
mkdir -p /tmp/rpmtest
rpm --dbpath /tmp/rpmtest --initdb

# 4. Verify directory structure
ls -la /tmp/rpmtest/
# Should show: jsonzstd/ directory

ls -la /tmp/rpmtest/jsonzstd/
# Should show: manifest.json.zstd (after first package install)

# 5. Get a test package
# Option A: Inside the container, use the included test packages:
TESTRPM=/srv/rpm/tests/data/RPMS/hello-2.0-1.x86_64.rpm

# Option B: Download a package from Fedora repositories:
# dnf download --destdir=/tmp bash
# TESTRPM=/tmp/bash-*.rpm

# Option C: Create a minimal test package:
# mkdir -p /tmp/build/{BUILD,RPMS,SOURCES,SPECS,SRPMS}
# cat > /tmp/build/SPECS/test.spec << 'EOF'
# Name: testpkg
# Version: 1.0
# Release: 1
# Summary: Test package
# License: MIT
# %description
# Test
# %files
# EOF
# rpmbuild --define "_topdir /tmp/build" -bb /tmp/build/SPECS/test.spec
# TESTRPM=/tmp/build/RPMS/x86_64/testpkg-1.0-1.x86_64.rpm

# 6. Install the package
rpm --dbpath /tmp/rpmtest -ivh --nodeps --nosignature $TESTRPM

# 7. Examine the database files
ls -la /tmp/rpmtest/jsonzstd/
# Should show: manifest.json.zstd and 00000001.json.zstd

# 8. View manifest content
zstd -d -c /tmp/rpmtest/jsonzstd/manifest.json.zstd

# 9. Query installed packages
rpm --dbpath /tmp/rpmtest -qa
rpm --dbpath /tmp/rpmtest -qi hello  # or your package name

# 10. Remove package
rpm --dbpath /tmp/rpmtest -e --nodeps hello  # or your package name

# 11. Verify removal
rpm --dbpath /tmp/rpmtest -qa
ls -la /tmp/rpmtest/jsonzstd/
# Package file should be removed
```

### Example Test Session

```bash
$ podman run --rm -i rpm-jsonzstd /bin/bash -c '
echo "%_db_backend jsonzstd" >> /etc/rpm/macros
mkdir -p /tmp/test
rpm --dbpath /tmp/test --initdb
rpm --dbpath /tmp/test -ivh --nodeps --nosignature \
    /srv/rpm/tests/data/RPMS/hello-2.0-1.x86_64.rpm
echo "=== Installed packages ==="
rpm --dbpath /tmp/test -qa
echo "=== Database files ==="
ls -la /tmp/test/jsonzstd/
echo "=== Manifest ==="
zstd -d -c /tmp/test/jsonzstd/manifest.json.zstd
'
```

Expected output:

```text
=== Installed packages ===
hello-2.0-1.x86_64
=== Database files ===
total 8
drwxr-xr-x. 2 root root   96 Nov 25 12:00 .
drwxr-xr-x. 3 root root   58 Nov 25 12:00 ..
-rw-r--r--. 1 root root 2312 Nov 25 12:00 00000001.json.zstd
-rw-r--r--. 1 root root   66 Nov 25 12:00 manifest.json.zstd
=== Manifest ===
{
  "version": 1,
  "nextHdrNum": 2,
  "packages": [1]
}
```

## Limitations

1. **Startup time**: Indexes are rebuilt on each database open, which may be slower for systems with many packages. This is acceptable for container use cases where the database is typically small.

2. **Concurrent access**: The current implementation uses simple file locking. Heavy concurrent access patterns may need additional synchronization.

3. **No incremental index files**: All indexes are memory-only. A future enhancement could add optional persistent index files for faster startup on large databases.

## Converting Existing Databases

To convert an existing rpmdb to JSON-ZSTD format:

```bash
# Rebuild the database with the new backend
rpm --dbpath /var/lib/rpm --rebuilddb --define '%_db_backend jsonzstd'
```

## Troubleshooting

**Backend not available:**

```text
invalid %_db_backend: jsonzstd
```

Ensure RPM was built with `-DENABLE_JSONZSTD=ON`.

**Database not created:**
Check that the parent directory exists and has write permissions.

**Query returns empty results:**
Verify `%_db_backend` is set correctly and the jsonzstd directory contains package files.

**"Found sqlite rpmdb.sqlite database while attempting jsonzstd backend":**
This warning appears when an existing database in a different format is found.
RPM auto-detects and uses the existing backend to prevent data loss. To convert
to jsonzstd, use `rpm --dbpath /var/lib/rpm --define "%_db_backend jsonzstd" --define "%_dbpath /var/lib/rpm" --rebuilddb`.

## License

This implementation is part of RPM and is licensed under the same terms (GPL-2.0-or-later).
