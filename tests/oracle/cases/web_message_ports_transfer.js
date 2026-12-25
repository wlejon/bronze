// A transferred port is detached where it came from, and an event's `ports` is
// one frozen array.

const attempt = (f) => {
  try {
    f();
    return "none";
  } catch (e) {
    return e.name;
  }
};

async function main() {
  const { port1, port2 } = new MessageChannel();
  const init = [port1];
  const ev = new MessageEvent("message", { ports: init });
  console.log("frozen", Object.isFrozen(ev.ports), ev.ports === ev.ports, ev.ports !== init, Object.isFrozen(init));
  console.log("no ports", new MessageEvent("message").ports.length);

  // Queued messages go with the port; the one left behind neither sends nor
  // receives, and cannot be transferred again.
  port1.postMessage("queued");
  const moved = structuredClone(port2, { transfer: [port2] });
  console.log("again", attempt(() => structuredClone(port2, { transfer: [port2] })));
  console.log("send", attempt(() => port2.postMessage("lost")));
  const got = [];
  port2.onmessage = () => got.push("left behind");
  await new Promise((resolve) => {
    moved.onmessage = (e) => {
      got.push(e.data);
      if (got.length === 2) resolve();
    };
    port1.postMessage("sent later");
  });
  console.log(got.join(","));

  const outer = new MessageChannel();
  const inner = new MessageChannel();
  await new Promise((resolve) => {
    outer.port2.onmessage = (e) => {
      console.log("carried", e.ports.length, Object.isFrozen(e.ports), e.data.port === e.ports[0]);
      resolve();
    };
    outer.port1.postMessage({ port: inner.port1 }, [inner.port1]);
    console.log("posted twice", attempt(() => outer.port1.postMessage(inner.port1, [inner.port1])));
  });
  for (const p of [port1, moved, outer.port1, outer.port2, inner.port2]) p.close();
}

main();
