# Local package example

From the repository root with both tools installed and `bin` on PATH:

~~~text
coval fetch --manifest-path examples/packages/vortex-packer/coval.toml --offline
coval check --manifest-path examples/packages/vortex-packer/coval.toml --offline --locked
coval run --manifest-path examples/packages/vortex-packer/coval.toml --offline --locked
coval test --manifest-path examples/packages/vortex-packer/coval.toml --offline --locked --release
~~~

The first command prepares or validates the local graph lock; subsequent commands freeze its selections. The application and test return zero after calling a function from the separate package `vortex-common` through the explicit import alias `vortex_common`. All sources are local and no C interoperability is implied.
