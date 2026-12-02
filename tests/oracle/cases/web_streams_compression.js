// WinterCG Streams + CompressionStream / DecompressionStream + Blob.stream + async Response body

async function main() {
  // 1. WritableStream (sync/async sink, backpressure, close, abort)
  const sinkChunks = [];
  let closed = false;
  const ws = new WritableStream(
    {
      async write(chunk) {
        await Promise.resolve();
        sinkChunks.push(chunk);
      },
      close() {
        closed = true;
      },
    },
    { highWaterMark: 2 }
  );
  console.log("ws_locked0", ws.locked);
  const w = ws.getWriter();
  console.log("ws_locked1", ws.locked, "ds0", w.desiredSize);
  const p1 = w.write("a");
  const p2 = w.write("b");
  console.log("ws_ds_full", w.desiredSize);
  await Promise.all([p1, p2]);
  await w.ready;
  console.log("ws_ds_after", w.desiredSize);
  await w.close();
  await w.closed;
  w.releaseLock();
  console.log("ws_done", sinkChunks.join(","), closed, ws.locked);

  // Abort test
  let abortReason = null;
  const wsAbort = new WritableStream({
    abort(r) {
      abortReason = r;
    },
  });
  await wsAbort.abort("stop-now");
  console.log("ws_abort", abortReason);

  // 2. TransformStream + pipeThrough + pipeTo
  const ts = new TransformStream({
    transform(chunk, ctrl) {
      ctrl.enqueue(chunk.toUpperCase());
    },
    flush(ctrl) {
      ctrl.enqueue("!");
    },
  });
  const src = new ReadableStream({
    start(ctrl) {
      ctrl.enqueue("hello");
      ctrl.enqueue(" ");
      ctrl.enqueue("world");
      ctrl.close();
    },
  });
  const pipedOut = [];
  await src.pipeThrough(ts).pipeTo(
    new WritableStream({
      write(chunk) {
        pipedOut.push(chunk);
      },
    })
  );
  console.log("pipe_out", pipedOut.join(""));

  // 3. CompressionStream + DecompressionStream round-trip across all 3 formats
  const te = new TextEncoder();
  const td = new TextDecoder();
  const sampleText =
    "The quick brown fox jumps over the lazy dog. ".repeat(40) + "0123456789abcdef";
  const sampleBytes = te.encode(sampleText);

  for (const fmt of ["gzip", "deflate", "deflate-raw"]) {
    // Multi-chunk compress + decompress via pipeThrough + Response.bytes()
    const chunkedSrc = new ReadableStream({
      start(ctrl) {
        ctrl.enqueue(sampleBytes.subarray(0, 123));
        ctrl.enqueue(sampleBytes.subarray(123, 777));
        ctrl.enqueue(sampleBytes.subarray(777));
        ctrl.close();
      },
    });
    const compressed = await new Response(
      chunkedSrc.pipeThrough(new CompressionStream(fmt))
    ).bytes();
    const decompressed = await new Response(
      new Blob([compressed]).stream().pipeThrough(new DecompressionStream(fmt))
    ).bytes();
    console.log(
      "codec_rt",
      fmt,
      compressed.byteLength > 0 && compressed.byteLength < sampleBytes.byteLength,
      td.decode(decompressed) === sampleText
    );

    // Empty input round-trip
    const emptyComp = await new Response(
      new Blob([]).stream().pipeThrough(new CompressionStream(fmt))
    ).bytes();
    const emptyDecomp = await new Response(
      new Blob([emptyComp]).stream().pipeThrough(new DecompressionStream(fmt))
    ).bytes();
    console.log("codec_empty", fmt, emptyDecomp.byteLength);
  }

  // 4. Concurrent Response(cs.readable).bytes() + writer.write()/close() (pdf.js pattern)
  {
    const cs = new CompressionStream("deflate");
    const writer = cs.writable.getWriter();
    const writePromise = writer.write(sampleBytes).then(() => writer.close());
    const [compressed] = await Promise.all([
      new Response(cs.readable).bytes(),
      writePromise,
    ]);
    const ds = new DecompressionStream("deflate");
    const dWriter = ds.writable.getWriter();
    const dWriteProm = dWriter.write(compressed).then(() => dWriter.close());
    const [text] = await Promise.all([
      new Response(ds.readable).text(),
      dWriteProm,
    ]);
    console.log("pdfjs_pattern", compressed.byteLength > 0, text === sampleText);
  }

  // 5. Error handling: unknown format, corrupt data, truncated data
  let badFmt = false;
  try {
    new CompressionStream("brotli-invalid");
  } catch (e) {
    badFmt = e instanceof TypeError;
  }
  console.log("bad_fmt", badFmt);

  let corruptErr = false;
  try {
    const ds = new DecompressionStream("gzip");
    const w2 = ds.writable.getWriter();
    const wp = w2.write(new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8])).then(() => w2.close());
    await Promise.all([new Response(ds.readable).bytes(), wp]);
  } catch (e) {
    corruptErr = e instanceof TypeError;
  }
  console.log("corrupt_err", corruptErr);

  let truncErr = false;
  try {
    const valid = await new Response(
      new Blob([te.encode("hello world")]).stream().pipeThrough(new CompressionStream("gzip"))
    ).bytes();
    const truncated = valid.subarray(0, valid.byteLength - 4);
    const ds = new DecompressionStream("gzip");
    const w3 = ds.writable.getWriter();
    const wp = w3.write(truncated).then(() => w3.close());
    await Promise.all([new Response(ds.readable).bytes(), wp]);
  } catch (e) {
    truncErr = e instanceof TypeError;
  }
  console.log("trunc_err", truncErr);

  // 6. Blob.stream() & Response.body / Response.blob() / bodyUsed rejection
  const b = new Blob(["alpha", "beta"], { type: "text/plain" });
  const r1 = new Response(b.stream(), { headers: { "content-type": "text/plain" } });
  console.log("resp_body_rs", r1.body instanceof ReadableStream, r1.bodyUsed);
  const b2 = await r1.blob();
  console.log("resp_blob", r1.bodyUsed, b2.size, b2.type, await b2.text());
  let usedRej = false;
  try {
    await r1.text();
  } catch (e) {
    usedRej = e instanceof TypeError;
  }
  console.log("resp_used_rej", usedRej);
  console.log("resp_null_body", new Response().body === null);
}

main();
