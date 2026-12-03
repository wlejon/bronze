// Oracle test: Event subclassing/constants/initEvent, AbortSignal->EventTarget, timers, AbortSignal.timeout, BroadcastChannel

// 1. Event subclassing, phase constants, initEvent
{
    class AppEvent extends Event {
        constructor(type, payload) {
            super(type, { bubbles: true, cancelable: true });
            this.payload = payload;
        }
    }
    const ev = new AppEvent("ping", 42);
    console.log(
        "event-sub:",
        ev instanceof Event,
        ev instanceof AppEvent,
        ev.type,
        ev.bubbles,
        ev.cancelable,
        ev.payload,
        Event.NONE,
        Event.CAPTURING_PHASE,
        Event.AT_TARGET,
        Event.BUBBLING_PHASE
    );
    ev.initEvent("pong", false, false);
    console.log("initEvent:", ev.type, ev.bubbles, ev.cancelable);
}

// 2. AbortSignal inherits EventTarget
{
    const ac = new AbortController();
    const sig = ac.signal;
    const log = [];
    sig.onabort = (e) => log.push("onabort:" + (e.target === sig) + ":" + (e.currentTarget === sig) + ":" + e.eventPhase);
    sig.addEventListener("abort", (e) => log.push("abort:" + e.type + ":" + (e.target === sig)));
    sig.addEventListener("custom", (e) => log.push("custom:" + e.type), { once: true });
    sig.dispatchEvent(new Event("custom"));
    sig.dispatchEvent(new Event("custom"));
    ac.abort("bye");
    console.log("sig-et:", sig instanceof EventTarget, sig.aborted, sig.reason, log.join("|"));
}

// 3. BroadcastChannel
async function testBroadcast() {
    const ch1 = new BroadcastChannel("room-a");
    const ch2 = new BroadcastChannel("room-a");
    const ch3 = new BroadcastChannel("room-b");
    const recv = [];
    ch1.addEventListener("message", (e) => recv.push("ch1:" + e.data.v));
    ch2.onmessage = (e) => recv.push("ch2:" + e.data.v + ":" + (e.target === ch2) + ":" + e.eventPhase);
    ch3.addEventListener("message", (e) => recv.push("ch3:" + e.data.v));

    const payload = { v: 123 };
    ch1.postMessage(payload);
    payload.v = 999; // structuredClone isolation check

    await new Promise((r) => setTimeout(r, 10));
    ch2.close();
    let closedErr = "";
    try {
        ch2.postMessage("fail");
    } catch (e) {
        closedErr = e.name;
    }
    ch1.close();
    ch3.close();
    console.log("bc:", ch1 instanceof EventTarget, ch1.name, recv.join(","), closedErr);
}

// 4. Timers & AbortSignal.timeout
async function testTimers() {
    const events = [];
    const cancelId = setTimeout(() => events.push("cancelled"), 5);
    clearTimeout(cancelId);

    await new Promise((resolve) => {
        setTimeout((a, b) => {
            events.push("timeout:" + a + "+" + b);
            resolve();
        }, 5, 3, 4);
    });

    await new Promise((resolve) => {
        let count = 0;
        const iv = setInterval(() => {
            count++;
            events.push("iv:" + count);
            if (count === 3) {
                clearInterval(iv);
                resolve();
            }
        }, 5);
    });

    const tSig = AbortSignal.timeout(10);
    await new Promise((resolve) => {
        const keep = setTimeout(() => {}, 200);
        tSig.addEventListener("abort", () => {
            clearTimeout(keep);
            events.push("to-abort:" + tSig.aborted + ":" + tSig.reason.name);
            resolve();
        });
    });

    console.log("timers:", events.join("|"));
}

(async () => {
    await testBroadcast();
    await testTimers();
})();
