// Oracle test: ReadableStream.{tee, from}, DefaultReader/Controller ctors, TextEncoderStream, TextDecoderStream

async function collect(stream) {
    const out = [];
    const reader = new ReadableStreamDefaultReader(stream);
    while (true) {
        const { value, done } = await reader.read();
        if (done) break;
        out.push(value);
    }
    return out;
}

(async () => {
    // 1. DefaultReader / DefaultController constructors
    let ctrlThrew = false;
    try {
        new ReadableStreamDefaultController();
    } catch (e) {
        ctrlThrew = e instanceof TypeError;
    }
    const base = new ReadableStream({
        start(c) {
            c.enqueue("a");
            c.enqueue("b");
            c.enqueue("c");
            c.close();
        },
    });
    const [b1, b2] = base.tee();
    const [r1, r2] = await Promise.all([collect(b1), collect(b2)]);
    console.log("tee:", ctrlThrew, r1.join(","), r2.join(","));

    // 2. ReadableStream.from (sync array + async generator)
    const fromArr = await collect(ReadableStream.from([10, 20, 30]));
    async function* agen() {
        yield "x";
        yield "y";
    }
    const fromAsync = await collect(ReadableStream.from(agen()));
    console.log("from:", fromArr.join(","), fromAsync.join(","));

    // 3. TextEncoderStream + TextDecoderStream with split surrogate & split multi-byte UTF-8
    const encStream = new TextEncoderStream();
    const decStream = new TextDecoderStream();
    const writer = encStream.writable.getWriter();
    writer.write("Hi \uD83D");
    writer.write("\uDE80!");
    writer.close();

    const encodedChunks = await collect(encStream.readable);
    const flat = [];
    for (const c of encodedChunks) for (const b of c) flat.push(b);
    console.log("enc-hex:", new Uint8Array(flat).toHex());

    // Feed split UTF-8 bytes of rocket emoji (F0 9F 9A 80) across chunks
    const dWriter = decStream.writable.getWriter();
    dWriter.write(new Uint8Array([0x48, 0x69, 0x20, 0xF0, 0x9F]));
    dWriter.write(new Uint8Array([0x9A, 0x80, 0x21]));
    dWriter.close();
    const decoded = (await collect(decStream.readable)).join("");
    console.log("dec:", encStream.encoding, decStream.encoding, decoded, decoded.length);
})();
