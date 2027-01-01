#!/bin/bash
#
# REQUIRED: ReferenceDir must already exist. It may be created by untaring a
# previous distribution.
#

# Error handling
set -e  # Exit on error
set -o pipefail

# Version information
OLD_BUILD=12
OLD_VERSION="2.14.0.$OLD_BUILD"
NEW_BUILD=13
NEW_VERSION="2.14.0.$NEW_BUILD"

# Directory structure
CHANGES_DIR=mux
REFERENCE_DIR=mux2.14_$OLD_BUILD
DISTRO_DIR=mux2.14
NEW_DIR=mux2.14_$NEW_BUILD

# The patch is a graft package (github.com/brazilofmux/graft).  It updates a
# whole installation, all or nothing, and refuses before any change if a file
# is not from one of the old releases.  Files in TOC.<type>.unpatched belong to
# the user: they are installed only where they are missing.
#
#   GRAFT=/path/to/graft.exe  goes into the patch archive as well, with its
#   GRAFT_LICENSES=/path      LICENSE and THIRD-PARTY.md from here
#   PATCH_FROM_BUILDS="10 11" old builds which the patch can update from; each
#                             needs its mux2.14_<build>_{src,bin} tree here
#
GRAFT=${GRAFT:-graft.exe}
GRAFT_LICENSES=${GRAFT_LICENSES:-$(dirname "$GRAFT")}
PATCH_FROM_BUILDS=${PATCH_FROM_BUILDS:-$((OLD_BUILD - 1)) $OLD_BUILD}

echo "Checking for required tools..."
for tool in "$GRAFT" zip sha256sum; do
    if ! command -v "$tool" &> /dev/null; then
        echo "$tool is required but not found."
        exit 1
    fi
done
for file in LICENSE THIRD-PARTY.md; do
    if [ ! -f "$GRAFT_LICENSES/$file" ]; then
        echo "$GRAFT_LICENSES/$file is missing.  Set GRAFT_LICENSES to the graft source."
        exit 1
    fi
done
for b in $PATCH_FROM_BUILDS; do
    for dist_type in src bin; do
        if [ ! -d "mux2.14_${b}_$dist_type" ]; then
            echo "PATCH_FROM_BUILDS names $b, but mux2.14_${b}_$dist_type/ does not exist."
            exit 1
        fi
    done
done

# Validate the table-of-contents lists before touching anything.
#
# The lists are the whole packaging model: a distribution is the PREVIOUS
# release plus whatever these name.  A list that contradicts itself or names
# a file that no longer exists produces a wrong tarball SILENTLY -- every
# checksum and every signature over the result still verifies, because the
# archive is intact.  It is just incomplete.  That is how 2.14.0.9 and
# 2.14.0.10 shipped a win32 source zip missing six sources netmux.vcxproj
# requires: they were on the copy list AND the delete list, and the delete
# runs second.
#
# Two invariants, both cheap, both failing loudly:
#   1. removed n (patchable u unpatched) = 0 -- a file cannot both ship and
#      be deleted; whichever the script does last wins by accident.
#   2. everything listed to ship exists in the tree -- catches paths left
#      behind by a move.
#
# The stronger check (every source the BUILD SYSTEM names is present in the
# output) cannot run here: it needs the packaged tree, and it is
# platform-specific -- Makefile.am on Unix, netmux.vcxproj on Windows.  That
# seam is exactly where the six hid, so run it against the built artifact.
#
validate_toc_lists() {
    local dist_type=$1
    local errors=0
    local ship_list conflict f

    ship_list=$(cat "win32/TOC.$dist_type.patchable" "win32/TOC.$dist_type.unpatched" \
                | sed 's/\r$//' | grep -v '^[[:space:]]*$' | sort -u)

    # Ignore case, as Windows does.  'game/startmux.wsf' on the removed list
    # took game/Startmux.wsf out of the 2.14.0.11 source package.
    #
    conflict=$(comm -12 <(echo "$ship_list" | tr '[:upper:]' '[:lower:]' | sort -u) \
                        <(sed 's/\r$//' "win32/TOC.$dist_type.removed" \
                          | grep -v '^[[:space:]]*$' \
                          | tr '[:upper:]' '[:lower:]' | sort -u))
    if [ -n "$conflict" ]; then
        echo "ERROR: win32/TOC.$dist_type.* lists both ship and delete these files:"
        echo "$conflict" | sed 's/^/    /'
        echo "  A file on the removed list is deleted after it is copied, so it"
        echo "  never ships.  Remove it from one list or the other."
        errors=$((errors + 1))
    fi

    while IFS= read -r f; do
        [ -z "$f" ] && continue
        if [ ! -e "$CHANGES_DIR/$f" ]; then
            echo "ERROR: win32/TOC.$dist_type.* lists '$f', which is not in $CHANGES_DIR/."
            errors=$((errors + 1))
        fi
    done <<< "$ship_list"

    return $errors
}

echo "Validating table-of-contents lists..."
toc_errors=0
for dist_type in src bin; do
    validate_toc_lists "$dist_type" || toc_errors=$((toc_errors + $?))
done
if [ "$toc_errors" -ne 0 ]; then
    echo "Refusing to build a distribution from inconsistent file lists."
    exit 1
fi
echo "  TOC lists consistent."

# The Windows package takes the JIT's library from game/bin, and there it is a
# copy.  An old one would be wrong in silence.
#
if ! cmp -s "$CHANGES_DIR/rv64/softlib.rv64" "$CHANGES_DIR/game/bin/softlib.rv64"; then
    echo "$CHANGES_DIR/game/bin/softlib.rv64 is not the one in $CHANGES_DIR/rv64/."
    exit 1
fi

# Function to clean files
clean_files() {
    local dir=$1
    shift

    for file in "$@"; do
        # A blank line in a TOC.removed list arrives here as an empty
        # element (mapfile -t preserves it; dounix.sh's unquoted word
        # splitting silently drops it, which is why the same blank line
        # is harmless there and fatal here).  "$dir/" exists, so without
        # this guard the loop runs rm on the distribution root itself:
        # plain rm refuses with "Is a directory" and set -e aborts the
        # release mid-build.  The rm -rf variant of this would not refuse.
        [ -z "$file" ] && continue
        if [ -e "$dir/$file" ]; then
            echo "Removing: $dir/$file"
            rm "$dir/$file"
        fi
    done
}

# Function to write the patch archive from the finished new tree
build_patch() {
    local dist_type=$1
    local name="mux-$OLD_VERSION-$NEW_VERSION.win32.$dist_type.patch"
    local package="mux-$NEW_VERSION.win32.$dist_type.gfp"
    local -a old_trees=()
    local from=""
    local b

    for b in $PATCH_FROM_BUILDS; do
        old_trees+=("mux2.14_${b}_$dist_type=2.14.0.$b")
        from="${from:+$from or }2.14.0.$b"
    done

    echo "Creating Windows $dist_type patch from $from..."
    rm -rf "patches_$dist_type" "$name.zip" "$name.7z"
    mkdir "patches_$dist_type"
    "$GRAFT" pack --label "$NEW_VERSION" \
        --user-file "win32/TOC.$dist_type.unpatched" \
        -o "patches_$dist_type/$package" "${NEW_DIR}_$dist_type" "${old_trees[@]}"
    # graft can write a package that it does not read: two names that differ
    # only in case are one file on Windows.  Stop here then.
    "$GRAFT" list "patches_$dist_type/$package" > /dev/null
    cp "$(command -v "$GRAFT")" "patches_$dist_type/graft.exe"
    cp "$GRAFT_LICENSES/LICENSE" "patches_$dist_type/graft-LICENSE.txt"
    cp "$GRAFT_LICENSES/THIRD-PARTY.md" "patches_$dist_type/graft-THIRD-PARTY.md"

    cat > "patches_$dist_type/README.txt" <<EOF
MUX $NEW_VERSION Patch Instructions (Windows, $dist_type)

This patch updates MUX $from to MUX $NEW_VERSION.
For any other version, use the full package.

1. Stop the game and make a backup of it.

2. Extract this archive to a folder, and open a command prompt there.

3. See what the patch would do.  This changes nothing:
   .\graft update --dry-run $package C:\\Path\\to\\mux2.14

4. Apply it:
   .\graft update $package C:\\Path\\to\\mux2.14

The folder is the one that contains CHANGES.md.  The patch is applied
completely or not at all.  Your configuration, database and login screens are
not changed.  If graft reports a conflict, it has changed nothing: a file is
not from one of the versions above, or you have edited it.  Use the full
package then.

graft: https://github.com/brazilofmux/graft
EOF
    zip -r "$name.zip" "patches_$dist_type/"
    sha256sum "$name.zip" > "$name.zip.sha256"
    if command -v 7z &> /dev/null; then
        7z a "$name.7z" "patches_$dist_type/"
        sha256sum "$name.7z" > "$name.7z.sha256"
    fi
}

# Function to process source and create patches
process_distribution() {
    local dist_type=$1  # "src" or "bin"
    
    echo "Building Windows $dist_type distribution..."
    
    # Read file lists
    local -a patchable_files=()
    local -a unpatched_files=()
    local -a remove_files=()
    mapfile -t patchable_files < "win32/TOC.$dist_type.patchable"
    mapfile -t unpatched_files < "win32/TOC.$dist_type.unpatched"
    mapfile -t remove_files < "win32/TOC.$dist_type.removed"
    
    # Prepare directories
    rm -rf "${NEW_DIR}_$dist_type" "$DISTRO_DIR"
    cp -r "${REFERENCE_DIR}_$dist_type" "${NEW_DIR}_$dist_type"
    
    # Copy patchable files
    echo "Copying patchable files for Windows $dist_type..."
    for file in "${patchable_files[@]}"; do
        mkdir -p "$(dirname "${NEW_DIR}_$dist_type/$file")"
        cp "$CHANGES_DIR/$file" "${NEW_DIR}_$dist_type/$file"
    done
    
    # Special Windows configurations for source
    if [ "$dist_type" = "src" ]; then
        cp "$CHANGES_DIR/include/autoconf-win32.h" "${NEW_DIR}_$dist_type/include/autoconf.h"
        cp "$CHANGES_DIR/modules/autoconf-win32.h" "${NEW_DIR}_$dist_type/modules/autoconf.h"
    fi
    
    # Remove files
    echo "Cleaning up removed files for Windows $dist_type..."
    clean_files "${NEW_DIR}_$dist_type" "${remove_files[@]}"
    
    chmod -R u+rw "${NEW_DIR}_$dist_type"
    
    # Copy unpatched files
    echo "Copying unpatched files for Windows $dist_type..."
    for file in "${unpatched_files[@]}"; do
        mkdir -p "$(dirname "${NEW_DIR}_$dist_type/$file")"
        cp "$CHANGES_DIR/$file" "${NEW_DIR}_$dist_type/$file"
    done
    
    # Final cleanup
    echo "Final cleanup of removed files for Windows $dist_type..."
    clean_files "${NEW_DIR}_$dist_type" "${remove_files[@]}"
    
    cp -r "${NEW_DIR}_$dist_type" "$DISTRO_DIR"
    
    # Create full distribution archives
    echo "Creating Windows $dist_type full distribution archives..."
    
    # ZIP format (primary Windows format)
    if [ -e "mux-$NEW_VERSION.win32.$dist_type.zip" ]; then
        rm "mux-$NEW_VERSION.win32.$dist_type.zip"
    fi
    zip -r "mux-$NEW_VERSION.win32.$dist_type.zip" "$DISTRO_DIR"
    
    # 7z format (also common on Windows)
    if command -v 7z &> /dev/null; then
        if [ -e "mux-$NEW_VERSION.win32.$dist_type.7z" ]; then
            rm "mux-$NEW_VERSION.win32.$dist_type.7z"
        fi
        7z a "mux-$NEW_VERSION.win32.$dist_type.7z" "$DISTRO_DIR"
    else
        echo "7z command not found, skipping .7z archive creation"
    fi
    
    # Generate checksums
    echo "Generating checksums for Windows $dist_type..."
    sha256sum "mux-$NEW_VERSION.win32.$dist_type.zip" > "mux-$NEW_VERSION.win32.$dist_type.zip.sha256"
    
    if command -v 7z &> /dev/null; then
        sha256sum "mux-$NEW_VERSION.win32.$dist_type.7z" > "mux-$NEW_VERSION.win32.$dist_type.7z.sha256"
    fi
    
    build_patch "$dist_type"

    echo "Process complete for $dist_type distribution!"
}

# Main execution
process_distribution "src"
process_distribution "bin"

echo "Windows build process completed successfully!"
echo "---------------------------------------------"
echo "Source distribution files:"
ls -la "mux-$OLD_VERSION-$NEW_VERSION.win32.src.patch."*
ls -la "mux-$NEW_VERSION.win32.src."*

echo "Binary distribution files:"
ls -la "mux-$OLD_VERSION-$NEW_VERSION.win32.bin.patch."*
ls -la "mux-$NEW_VERSION.win32.bin."*

echo "All files have been created successfully!"
