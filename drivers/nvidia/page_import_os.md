# RM imported page descriptors — unresolved ownership prerequisite

This note describes the pinned 620.73.04 ABI. There is no new provider,
arbitrary-PFN registration, user pinning, or imported memory mapping here.

* `nv_alias_pages` describes already-reserved **guest/carveout** backing
  (see vendor `os.c` guest/carveout branch and `kernel-open/nvidia/nv.c`).
  Its guest ID, contiguity, cache, and carveout semantics determine how
  cleanup releases the descriptor without freeing external memory. Ordinary
  native GA106 system allocations already use `nv_alloc_pages`; neither
  CPU-physical frames nor a zero guest ID prove guest/carveout authority.
* `nv_register_phys_pages` creates an OS-private descriptor over an array of
  physical pages. Its real callers are the privileged kernel OS_PHYS_ADDR
  descriptor path (e.g. external UVM allocations) and coherent-FB/NUMA
  mapping; the latter is not this native GA106 path. The current pinned ABI
  carries `nv_state_t *`, raw physical addresses, count, cache and an output
  descriptor pointer — **no source allocation handle or RM-client import
  authority**. Unregistration retires the descriptor independently of its
  original backing.
* `nv_register_user_pages` takes an actual OS-pinned process page array in
  `*priv_data`, derives physical addresses, and keeps the original array
  and import-private token. `nv_unregister_user_pages` restores the array
  and token to their original lifetime owner. A native borrowed host-frame
  descriptor is not a Linux `struct page *` array or a process pin.

The native allocator's current reference registry accurately tracks its own
frames, explicit pins, kernel-mapping references, compound backing and
retirement. Finding a PFN in that global registry proves allocation-pool
membership, **not the caller's authority to import that frame**. An adapter
pointer alone does not establish RM-client ownership; PFNs can be stale,
recycled, or refer to another allocation on the same GPU. Retaining such a
frame just makes the incorrect alias live longer.

A real provider needs an explicit owner-issued import lease bound to the
actual source allocation/generation, authorized client, exact frame range,
compatible cache mode, and receiver descriptor lifetime. The privileged
kernel-caller dispatch path must establish that authority before the vendor
PFN-only ABI is reached. Alias/import descriptors must have differentiated
refcounts and unregistration must release only their own held references,
never consume the original owner or treat physical addresses as IOVAs.
Guest/carveout/imported MMIO and DMA require independent ownership and
mapping services; none may be inferred from this lease.

User pages additionally require a real process identity, checked virtual
range and access permissions, a pin that prevents unmap/reuse until release,
and exact return of the original pin/import token. An ordinary copied user
buffer is not such a pin. Do not add unsupported-status stand-ins or
physical-address lookup callbacks merely to lower the raw import count.
