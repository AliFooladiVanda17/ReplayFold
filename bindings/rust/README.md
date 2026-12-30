# ReplayFold Rust SDK (`replayfold-sys` + `replayfold`)

Safe idiomatic Rust workspace over `replayfold_c` (C99 ABI v1.2; backward-compatible v1.1 surface) with `Arc`-guarded context lifetime, `SpanGuard` RAII, `Send`/`Sync` matching `replayfold_c.h`, SHM ring support, and W3C / 32-byte wire codecs.

> **Toolchain status:** `cargo` / `rustc` were not installed on the local Windows build host; this crate is CI-configured in `.github/workflows/ci.yml` and its `#[repr(C)]` struct sizes are cross-checked against compiler-verified `replayfold_c.h` v1.2 layouts (`assert!(size_of::<...>())`).

## Quickstart

```rust
let ctx = replayfold::Context::new(true)?;
let rec = ctx.open_recorder("app.rftb", 1, true)?;
let _span = rec.span("handle_order")?;
let (_id, msg_ctx) = rec.send("order.send", 1, b"{}", None)?;
let (tp, ts) = replayfold::format_w3c_headers(msg_ctx)?;
```

## Build & Test

```bash
REPLAYFOLD_LIB_DIR=/path/to/lib cargo test --manifest-path bindings/rust/Cargo.toml
```
