// Web atob/btoa DOMException & performance User Timing L3 + toJSON()

// 1. btoa / atob InvalidCharacterError DOMException
console.log("btoa ok:", btoa("hello world"), "atob ok:", atob("aGVsbG8gd29ybGQ="));

let btoaErr = null;
try { btoa("\u0100"); } catch (e) { btoaErr = e; }
console.log("btoa err:", btoaErr instanceof DOMException, btoaErr.name, btoaErr.code);

let atobErr1 = null;
try { atob("!!!"); } catch (e) { atobErr1 = e; }
console.log("atob err1:", atobErr1 instanceof DOMException, atobErr1.name, atobErr1.code);

let atobErr2 = null;
try { atob("a"); } catch (e) { atobErr2 = e; }
console.log("atob err2:", atobErr2 instanceof DOMException, atobErr2.name, atobErr2.code);

// 2. performance User Timing L3 + toJSON()
performance.clearMarks();
performance.clearMeasures();

const mStart = performance.mark("phase-start", { startTime: 100, detail: { step: 1 } });
const mEnd = performance.mark("phase-end", { startTime: 145, detail: "done" });
console.log("mark1:", mStart.name, mStart.entryType, mStart.startTime, mStart.duration, JSON.stringify(mStart.detail));
console.log("mark2:", mEnd.name, mEnd.startTime, mEnd.detail);

const meas1 = performance.measure("span-marks", { start: "phase-start", end: "phase-end", detail: { ok: true } });
console.log("meas1:", meas1.name, meas1.entryType, meas1.startTime, meas1.duration, JSON.stringify(meas1.detail));

const meas2 = performance.measure("span-dur", { start: 20, duration: 35, detail: 42 });
console.log("meas2:", meas2.startTime, meas2.duration, meas2.detail);

const meas3 = performance.measure("span-end-dur", { end: 80, duration: 25 });
console.log("meas3:", meas3.startTime, meas3.duration, meas3.detail);

const meas4 = performance.measure("span-classic", "phase-start", "phase-end");
console.log("meas4:", meas4.startTime, meas4.duration, meas4.detail);

const j = performance.toJSON();
console.log("perf toJSON:", typeof j === "object", typeof j.timeOrigin === "number", j.timeOrigin > 0);

let negErr = "";
try { performance.mark("bad", { startTime: -1 }); } catch (e) { negErr = e.name; }
console.log("mark neg:", negErr);
