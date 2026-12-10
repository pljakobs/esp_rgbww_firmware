#!/usr/bin/env bash
#
# Manage Lightinator's out-of-tree patches for the Sming framework.
#
# These patches must never be committed to the Sming fork; they live in
# docker/patches/ and are applied as uncommitted working-tree changes,
# both locally and in the CI container build (docker/Dockerfile).
#
# Usage:
#   tools/sming-patches.sh apply  [patch...]   Apply patches (idempotent)
#   tools/sming-patches.sh check  [patch...]   Report per-patch status
#   tools/sming-patches.sh revert [patch...]   Remove applied patches
#   tools/sming-patches.sh refresh <patch>     Regenerate a patch from the
#                                              current Sming working tree
#
# The Sming checkout is located via $SMING_ROOT, or derived from
# $SMING_HOME (its parent directory).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PATCH_DIR="${SMING_PATCH_DIR:-$SCRIPT_DIR/../docker/patches}"
PATCH_DIR="$(cd "$PATCH_DIR" && pwd)"

if [[ -z "${SMING_ROOT:-}" ]]; then
	if [[ -n "${SMING_HOME:-}" ]]; then
		SMING_ROOT="$(dirname "$SMING_HOME")"
	else
		echo "error: set SMING_ROOT or SMING_HOME" >&2
		exit 1
	fi
fi
if [[ ! -d "$SMING_ROOT/Sming" ]]; then
	echo "error: $SMING_ROOT does not look like a Sming checkout" >&2
	exit 1
fi

# Ordered manifest: "<patch file>:<target dir relative to SMING_ROOT>"
# The dispatcher patches are independent, including when both are applied.
MANIFEST=(
	"sming-cross-core-wakeup.patch:."
	"sming-dispatch-instrumentation.patch:."
	"sming-esp32-sdk-components.patch:."
	"sming-esp32-hardware-i2c.patch:."
)

usage() {
	sed -n '2,18p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
	exit 1
}

target_of() {
	local name="$1" entry
	for entry in "${MANIFEST[@]}"; do
		if [[ "${entry%%:*}" == "$name" ]]; then
			echo "${entry#*:}"
			return 0
		fi
	done
	return 1
}

# Select manifest entries; optional args restrict to named patches.
select_patches() {
	local requested=("$@") entry name found
	if [[ ${#requested[@]} -eq 0 ]]; then
		printf '%s\n' "${MANIFEST[@]}"
		return
	fi
	for name in "${requested[@]}"; do
		name="${name##*/}"
		found=
		for entry in "${MANIFEST[@]}"; do
			if [[ "${entry%%:*}" == "$name" ]]; then
				printf '%s\n' "$entry"
				found=1
			fi
		done
		if [[ -z "$found" ]]; then
			echo "error: unknown patch '$name'" >&2
			exit 1
		fi
	done
}

# status <patch path> <target dir> -> applied | missing | conflict | unavailable
patch_status() {
	local patch="$1" dir="$2"
	# git apply silently succeeds in an unpopulated submodule directory
	if [[ ! -e "$dir/.git" ]]; then
		echo unavailable
	elif git -C "$dir" apply --unidiff-zero --reverse --check "$patch" 2>/dev/null; then
		echo applied
	elif git -C "$dir" apply --unidiff-zero --check "$patch" 2>/dev/null; then
		echo missing
	else
		echo conflict
	fi
}

cmd_apply() {
	local entry name dir patch status rc=0
	while IFS= read -r entry; do
		name="${entry%%:*}"
		dir="$SMING_ROOT/${entry#*:}"
		patch="$PATCH_DIR/$name"
		status="$(patch_status "$patch" "$dir")"
		case "$status" in
		applied)
			echo "= $name: already applied"
			;;
		missing)
			git -C "$dir" apply --unidiff-zero "$patch"
			echo "+ $name: applied"
			;;
		conflict)
			echo "! $name: does not apply cleanly in $dir" >&2
			rc=1
			;;
		unavailable)
			echo "! $name: target $dir is not a populated git checkout" >&2
			rc=1
			;;
		esac
	done < <(select_patches "$@")
	return $rc
}

cmd_check() {
	local entry name dir status rc=0

	while IFS= read -r entry; do
		name="${entry%%:*}"
		dir="$SMING_ROOT/${entry#*:}"
		status="$(patch_status "$PATCH_DIR/$name" "$dir")"
		echo "$status: $name"
		[[ "$status" == conflict || "$status" == unavailable ]] && rc=1
	done < <(select_patches "$@")
	return $rc
}

cmd_revert() {
	local entries=() entry name dir patch status rc=0 i
	while IFS= read -r entry; do
		entries+=("$entry")
	done < <(select_patches "$@")
	# Reverse the manifest for consistency with apply.
	for ((i = ${#entries[@]} - 1; i >= 0; i--)); do
		entry="${entries[i]}"
		name="${entry%%:*}"
		dir="$SMING_ROOT/${entry#*:}"
		patch="$PATCH_DIR/$name"
		status="$(patch_status "$patch" "$dir")"
		case "$status" in
		applied)
			git -C "$dir" apply --unidiff-zero --reverse "$patch"
			echo "- $name: reverted"
			;;
		missing)
			echo "= $name: not applied"
			;;
		conflict)
			echo "! $name: cannot revert cleanly in $dir" >&2
			rc=1
			;;
		unavailable)
			echo "= $name: target $dir not populated, nothing to revert"
			;;
		esac
	done
	return $rc
}

cmd_refresh() {
	[[ $# -eq 1 ]] || usage
	local name="${1##*/}" reldir dir patch files=() entry other
	reldir="$(target_of "$name")" || {
		echo "error: unknown patch '$name'" >&2
		exit 1
	}
	dir="$SMING_ROOT/$reldir"
	patch="$PATCH_DIR/$name"
	# Files covered by the current version of the patch
	while IFS= read -r f; do
		files+=("$f")
	done < <(git -C "$dir" apply --numstat "$patch" 2>/dev/null | cut -f3)
	if [[ ${#files[@]} -eq 0 ]]; then
		echo "error: cannot determine file list from $patch" >&2
		exit 1
	fi
	# refresh captures the full working-tree diff of these files, so any
	# other manifest patch touching the same files must be reverted first.
	for entry in "${MANIFEST[@]}"; do
		other="${entry%%:*}"
		[[ "$other" == "$name" ]] && continue
		[[ "${entry#*:}" == "$reldir" ]] || continue
		if [[ "$(patch_status "$PATCH_DIR/$other" "$SMING_ROOT/${entry#*:}")" == applied ]]; then
			if git -C "$dir" apply --numstat "$PATCH_DIR/$other" 2>/dev/null | cut -f3 |
				grep -qxF -f <(printf '%s\n' "${files[@]}"); then
				echo "error: revert $other first (shares files with $name)" >&2
				exit 1
			fi
		fi
	done
	local refreshed
	refreshed="$(python3 "$SCRIPT_DIR/sming-patch-diff.py" "$dir" "$name" "${files[@]}")"
	printf '%s\n' "$refreshed" >"$patch"
	echo "refreshed $name ($(git -C "$dir" apply --numstat "$patch" | wc -l) files)"
}

cmd="${1:-}"
shift || true
case "$cmd" in
apply) cmd_apply "$@" ;;
check) cmd_check "$@" ;;
revert) cmd_revert "$@" ;;
refresh) cmd_refresh "$@" ;;
*) usage ;;
esac
