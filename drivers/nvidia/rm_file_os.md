# Full RM per-open file authorization (future, not implemented)

This is an architectural blocker for the raw full-RM closure. The shipped
version-negotiation `/dev/nvidiactl` remains a different native per-open
device. Its context is not an NVIDIA `nv_file_private_t` and must never
authorize access to a GPU or RM resource.

## Pinned 620.73.04 contract

The vendor's `kernel-open/nvidia/nv.c` allocates a distinct zero-initialized
`nv_linux_file_private_t` per open. The embedded `nv_file_private_t` holds
exported handles, control-file attachment/refcount, client-cleanup state and
an event-posting reference count. GPU open/close also takes and releases the
actual device's usage reference under its device lifecycle lock.

* `nv_get_file_private(fd, &os_private)`: get the current process's actual
  NVIDIA file and hold its reference; return its embedded file-private state.
  Both returned values are null on failure.
* `nv_put_file_private(os_private)`: release the specific held file reference.
* `nv_get_state_ptr_from_nvfp(nvfp)`: return the state associated with that
  exact live file-private object.
* `nv_match_gpu_os_info(nv, os_info)` and `nv_is_gpu_accessible(nv)`:
  match a genuine GPU file for the same device state, or search the current
  process's actual GPU file descriptors. PCI IDs, an enumerated adapter, a
  version-only control descriptor and a caller-supplied pointer are not file
  authorization.

The vendor `rm_cleanup_file_private` implementation in
`src/nvidia/arch/nvalloc/unix/src/osapi.c` needs the real system object,
resource server and RMAPI locks. It frees exported handles, disables RM
clients, may schedule deferred client cleanup and drops the control-file
reference. Its void return is not an independent completion certificate:
an RMAPI prologue or lock failure may leave cleanup unfinished. The Linux
file free path also waits for in-flight event posts and frees OS-specific
mapping/event state.

## Existing native primitives and missing prerequisites

Nekotia already has the exact typed acquisition transaction
`vfs::acquire_current_per_open`: it checks the caller's fd table under the
process lock, matches the registered per-open ops pointer and access flags,
then retains a `vfs::File` reference. `vfs::per_open_context` examines a
held file against that exact ops type. `vfs::dup` and `vfs::close` implement
the actual file lifetime. Do not replace these with fd-number, path, PID,
raw-pointer, or PCI based guesses.

A real raw provider can be completed only when all of the following are
established:

1. Full RM root initialization and an actual registered, activated GPU state
   with a device usage pin and safe removal/teardown state. Today the native
   PCI adapter is software-only preattach state; DMA/IRQ and real activation
   are absent.
2. Distinct typed GPU/control VFS per-open operations, an authorized actual GPU
   open, and a native allocation embedding the vendor file-private structure.
   The existing version-only control operations must not be repurposed.
3. A checked RM ioctl dispatcher for those real file contexts. In particular,
   no unvalidated user buffer, file handle, or mapping request can be passed
   into a partial resource server.
4. Held references using the existing VFS acquisition, exact native wrapper
   identity, stable GPU usage pin, and current-process fd-table matching.
   The opaque OS-private handle must represent that held reference; unknown,
   stale, wrong-device, control-only and non-NVIDIA descriptors fail.
5. A sleepable native cleanup path retaining ownership after final VFS close.
   `PerOpenDeviceOps::close` is explicitly nonblocking, so vendor cleanup
   cannot run in the close callback. Completion must account for RM clients,
   exported handles, control-file references, event posts, queued cleanup
   and mapping state before freeing the wrapper or dropping the GPU usage pin.
   An uncertain cleanup retains/quarantines state, not a use-after-free.
6. Publication and failure rollback that leave no device node, callbacks or
   work referring to an unloaded module or incomplete RM root.

Only after these predicates are implemented should the five ABI callbacks
above be linked into the full native RM provider. Do not install a
fake-ready/always-allow/empty provider into the partial signed driver merely
to lower its missing-import count.

## Required future regression coverage

Exercise actual typed GPU opens after real activation, not synthetic PCI
matches: independent opens and duplicated/inherited descriptors, foreign and
control descriptor rejection, exact same-GPU matching, held reference surviving
an fd close/reuse, current-process access revoked when its last GPU fd closes,
and last-reference cleanup of genuine RM state without callbacks or leaked
usage refs. Include failure rollback/cleanup timeout checks. These are future
acceptance criteria, not verified capabilities of the current port.
