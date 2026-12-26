fn main() -> replayfold::Result<()> {
    let ctx = replayfold::Context::new(true)?;
    let rec = ctx.open_recorder("rust_quickstart.rftb", 1, true)?;
    let _span = rec.span("order_flow")?;
    let (_ev_id, msg_ctx) = rec.send("order.send", 1, b"{}", None)?;
    let (tp, ts) = replayfold::format_w3c_headers(msg_ctx)?;
    let _wire = replayfold::encode_binary_header(replayfold::TraceContext {
        trace_id_hi: 0,
        ..msg_ctx
    })?;
    println!("traceparent={tp} tracestate={ts}");
    rec.checkpoint("state", br#"{"pos":1}"#, &[])?;
    Ok(())
}
