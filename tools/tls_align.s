// Bionic on ARM64 requires the main executable's TLS segment to be aligned to 64
// bytes; hand-driving ld.lld (as tools/build_host.py does) yields 8, from a lone
// thread_local pointer, and linker64 then refuses the binary with "executable's TLS
// segment is underaligned". Raising the alignment is only a matter of contributing a
// .tbss section that asks for it. Linked into the probe_boot executable.
    .section .tbss,"awT",%nobits
    .p2align 6
probe_tls_pad:
    .zero 64
