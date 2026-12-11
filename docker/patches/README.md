# Sming patches for Lightinator

These patches contain Lightinator-specific changes and temporary framework fixes.
They must **never be committed** to
the Sming fork (`pljakobs/Sming`) — the fork carries only submodule pins and
temporary commits that are in flight as upstream contributions.

The patches are applied as *uncommitted working-tree changes*:

- **CI container build**: `docker/Dockerfile` copies this directory and runs
  `tools/sming-patches.sh apply` against `/opt/Sming` before compiling.
  The applied set is recorded in the image's
  `io.lightinator.framework.patches` label
  (`.github/workflows/build-container.yml`).
- **Locally**: `make sming-patches-apply` applies them to the checkout
  referenced by `$SMING_HOME`. Use `make sming-patches-check` to inspect
  state and `make sming-patches-revert` to restore a pristine tree
  (e.g. before pulling upstream or regenerating a patch).

## Patch inventory

| Patch | Target | Purpose |
|-------|--------|---------|
| `sming-dispatch-instrumentation.patch` | Sming root | `SMING_RELEASE`-gated dispatch stats/trace in `esp_tasks.h`/`tasks.cpp` |
| `sming-cross-core-wakeup.patch` | Sming root | Functional fix: critical-section protection of the tcpip wakeup flag and reservation reset after mailbox rejection |
| `sming-esp32-sdk-components.patch` | Sming root | Adds `esp_lcd` (+ `esp_psram` on S3) IDF components for RGB-panel display drivers |
| `sming-esp32-hardware-i2c.patch` | Sming root | Backs `TwoWire` with the IDF `i2c_master` hardware driver, including bus reset/recovery after NACK or timeout |

The ordered manifest lives in `tools/sming-patches.sh`; add new patches there
and to the container label in `.github/workflows/build-container.yml`.
When selecting patches by name, the script validates the entire selection
before applying, checking or reverting any of them.

The two dispatcher patches are independent. Either can be applied or reverted
with or without the other; applying both in either order gives identical source.
For example, to disable only the functional fix while keeping measurements:

```sh
tools/sming-patches.sh revert sming-cross-core-wakeup.patch
tools/sming-patches.sh check
tools/sming-patches.sh apply sming-cross-core-wakeup.patch
```

The patches use individually anchored, one-sided context hunks to avoid
overlapping neighboring edits. The script uses `git apply --unidiff-zero` to
accept this context format; every hunk still checks unchanged context.
Use that option for manual apply/reverse operations too.

Worker affinity is implemented in Esp32HardwarePwm itself, not as a patch.
Its `HWPWM_SERVICE_CORE` build setting defaults to empty (unpinned); Lightinator
defaults it to `LED_WORKER_CORE`. The CI Sming submodule pin must reference a
published Esp32HardwarePwm commit containing that setting before rebuilding the
container without the former affinity patch.

The cross-core wakeup patch remains independent of affinity: an unpinned worker
can also post callbacks from another CPU. Dispatcher synchronization and mailbox
failure handling are general Sming bugfix candidates. The current patch clears
the wakeup reservation after mailbox rejection, allowing a later post to retry;
it does not itself schedule a retry or guarantee eventual callback delivery.

## Updating a patch

1. Apply the patch set, edit the Sming working tree directly.
2. Revert any other patch sharing the same files first, so its changes are not
   captured in the refreshed patch.
3. Run `tools/sming-patches.sh refresh <patch-name>` to regenerate the patch
   from the working-tree diff. The context generator preserves independent
   anchors; do not replace these dispatcher patches with a plain `git diff`.
4. Commit the regenerated patch file **in this repository**, not in Sming.

Run `python3 tests/test_dispatch_trace.py` after updating dispatcher patches.
It checks both application orders, individual removal, refresh, and compiled
dispatcher behavior with neither patch, either alone, and both together.
