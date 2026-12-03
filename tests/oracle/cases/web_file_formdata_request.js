// Oracle test: File, FormData, Request, Response.{error, redirect, clone, formData}

(async () => {
    // 1. File
    const f = new File(["hello ", new Uint8Array([119, 111, 114, 108, 100])], "greet.txt", {
        type: "text/plain",
        lastModified: 1700000000000,
    });
    console.log(
        "file:",
        f instanceof Blob,
        f instanceof File,
        f.name,
        f.size,
        f.type,
        f.lastModified,
        await f.text(),
        await f.slice(0, 5).text()
    );

    // 2. FormData
    const fd = new FormData();
    fd.append("user", "alice");
    fd.append("tag", "a");
    fd.append("tag", "b");
    fd.append("doc", f);
    fd.set("user", "bob");
    console.log(
        "fd:",
        fd.has("user"),
        fd.get("user"),
        fd.getAll("tag").join(","),
        fd.get("doc") instanceof File,
        fd.get("doc").name
    );
    const pairs = [];
    for (const [k, v] of fd) {
        pairs.push(k + "=" + (typeof v === "string" ? v : v.name));
    }
    console.log("fd-iter:", pairs.join(";"));

    // 3. Response.{error, redirect, clone, formData}
    const rErr = Response.error();
    const rRedir = Response.redirect("https://example.com/dest", 301);
    console.log(
        "resp-static:",
        rErr.type,
        rErr.status,
        rErr.ok,
        rRedir.status,
        rRedir.headers.get("location")
    );

    const r1 = new Response(fd);
    const r2 = r1.clone();
    const parsed1 = await r1.formData();
    const parsed2 = await r2.formData();
    console.log(
        "resp-fd:",
        parsed1.get("user"),
        parsed1.getAll("tag").join(","),
        parsed1.get("doc").name,
        await parsed1.get("doc").text(),
        parsed2.get("user")
    );

    const urlEnc = new Response("a=1&b=two+words&a=3", {
        headers: { "content-type": "application/x-www-form-urlencoded" },
    });
    const parsedUrl = await urlEnc.formData();
    console.log("resp-urlenc:", parsedUrl.getAll("a").join(","), parsedUrl.get("b"));

    // 4. Request
    const req = new Request("https://example.com/api", {
        method: "post",
        headers: { "X-Test": "1" },
        body: JSON.stringify({ ok: true }),
    });
    const reqClone = req.clone();
    let getBodyThrew = false;
    try {
        new Request("https://example.com/", { method: "GET", body: "nope" });
    } catch (e) {
        getBodyThrew = e instanceof TypeError;
    }
    console.log(
        "req:",
        req.method,
        req.url,
        req.headers.get("x-test"),
        req.signal instanceof AbortSignal,
        req.bodyUsed,
        (await req.json()).ok,
        req.bodyUsed,
        await reqClone.text(),
        getBodyThrew
    );
})();
