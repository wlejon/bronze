// WinterCG MessageEvent, MessagePort, MessageChannel & transfer semantics

async function main() {
  // 1. MessageEvent & Event inheritance
  const me = new MessageEvent("message", {
    data: { k: 42 },
    origin: "https://example.test",
    lastEventId: "id-7",
  });
  console.log(
    "me_props",
    me instanceof Event,
    me instanceof MessageEvent,
    me.type,
    me.data.k,
    me.origin,
    me.lastEventId,
    me.source === null,
    me.ports.length
  );

  // 2. Illegal MessagePort constructor
  let portIllegal = false;
  try {
    new MessagePort();
  } catch (e) {
    portIllegal = e instanceof TypeError;
  }
  console.log("port_illegal", portIllegal);

  // 3. MessageChannel basic ping-pong via onmessage (implicit start)
  const ch1 = new MessageChannel();
  console.log(
    "ch_types",
    ch1.port1 instanceof EventTarget,
    ch1.port1 instanceof MessagePort,
    ch1.port2 instanceof MessagePort
  );

  const received1 = await new Promise((resolve) => {
    const items = [];
    ch1.port2.onmessage = (ev) => {
      items.push(ev.data);
      if (items.length === 2) resolve(items);
    };
    ch1.port1.postMessage("first");
    ch1.port1.postMessage({ n: 2 });
  });
  console.log("ping_pong", received1[0], received1[1].n);
  ch1.port1.close();
  ch1.port2.close();

  // 4. addEventListener queues until start() is called
  const ch2 = new MessageChannel();
  const order = [];
  ch2.port2.addEventListener("message", (ev) => {
    order.push("got:" + ev.data);
  });
  ch2.port1.postMessage("queued");
  await Promise.resolve();
  await Promise.resolve();
  order.push("before-start");
  ch2.port2.start();
  await new Promise((r) => {
    ch2.port2.addEventListener("message", (ev) => {
      if (ev.data === "done") r();
    });
    ch2.port1.postMessage("done");
  });
  console.log("start_order", order.join("|"));
  ch2.port1.close();
  ch2.port2.close();

  // 5. ArrayBuffer transfer via postMessage detaches source
  const ch3 = new MessageChannel();
  const ab = new ArrayBuffer(4);
  new Uint8Array(ab).set([10, 20, 30, 40]);
  const recvBuf = await new Promise((resolve) => {
    ch3.port2.onmessage = (ev) => resolve(ev.data);
    ch3.port1.postMessage(ab, [ab]);
  });
  console.log(
    "ab_transfer",
    ab.byteLength,
    recvBuf.byteLength,
    Array.from(new Uint8Array(recvBuf)).join(",")
  );
  ch3.port1.close();
  ch3.port2.close();

  // 6. MessagePort transfer via postMessage & structuredClone
  const outer = new MessageChannel();
  const inner = new MessageChannel();
  const transferredPort = await new Promise((resolve) => {
    outer.port2.onmessage = (ev) => {
      console.log("port_in_event", ev.ports.length, ev.data === ev.ports[0]);
      resolve(ev.ports[0]);
    };
    outer.port1.postMessage(inner.port2, [inner.port2]);
  });
  const innerReply = await new Promise((resolve) => {
    transferredPort.onmessage = (ev) => resolve(ev.data);
    inner.port1.postMessage("through-transferred-port");
  });
  console.log("port_transfer_msg", innerReply);
  outer.port1.close();
  outer.port2.close();
  inner.port1.close();
  transferredPort.close();

  // structuredClone({ transfer: [port] })
  const ch4 = new MessageChannel();
  const clonedPort = structuredClone(ch4.port2, { transfer: [ch4.port2] });
  const scMsg = await new Promise((resolve) => {
    clonedPort.onmessage = (ev) => resolve(ev.data);
    ch4.port1.postMessage("via-structuredClone");
  });
  console.log("sc_port_transfer", scMsg);
  ch4.port1.close();
  clonedPort.close();

  // 7. DataCloneError checks: self transfer, untransferred port, duplicate transfer, detached buffer
  const ch5 = new MessageChannel();
  const errs = [];
  for (const fn of [
    () => ch5.port1.postMessage(ch5.port1, [ch5.port1]),
    () => structuredClone(ch5.port1),
    () => {
      const b = new ArrayBuffer(4);
      structuredClone(b, { transfer: [b, b] });
    },
    () => {
      const b = new ArrayBuffer(4);
      structuredClone(b, { transfer: [b] });
      structuredClone(b, { transfer: [b] });
    },
  ]) {
    try {
      fn();
      errs.push("none");
    } catch (e) {
      errs.push(e.name);
    }
  }
  console.log("clone_errs", errs.join(","));
  ch5.port1.close();
  ch5.port2.close();
}

main();
