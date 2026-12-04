// WinterCG URLPattern, Navigator/navigator, CountQueuingStrategy, ByteLengthQueuingStrategy

// 1. URLPattern
const p1 = new URLPattern("https://example.com/books/:id");
console.log("up1 test hit:", p1.test("https://example.com/books/42"));
console.log("up1 test miss:", p1.test("https://example.com/authors/42"));
const m1 = p1.exec("https://example.com/books/42");
console.log("up1 id:", m1.pathname.groups.id, "host:", m1.hostname.input, "proto:", m1.protocol.input);
console.log("up1 props:", p1.protocol, p1.hostname, p1.pathname, p1.hasRegExpGroups);
console.log("up1 tag:", Object.prototype.toString.call(p1));

const p2 = new URLPattern({ pathname: "/api/:version/items/:id(\\d+)" });
console.log("up2 hasRx:", p2.hasRegExpGroups);
console.log("up2 hit:", p2.test("https://foo.test/api/v2/items/999"));
console.log("up2 miss:", p2.test("https://foo.test/api/v2/items/abc"));
const m2 = p2.exec("https://foo.test/api/v2/items/999");
console.log("up2 groups:", m2.pathname.groups.version, m2.pathname.groups.id);

const p3 = new URLPattern("/users/:name?", "https://api.example.org");
console.log("up3 with:", p3.exec("https://api.example.org/users/alice").pathname.groups.name);
console.log("up3 without:", p3.exec("https://api.example.org/users").pathname.groups.name);

const p4 = new URLPattern({ pathname: "/Files/*" }, { ignoreCase: true });
console.log("up4 ic:", p4.test("https://x.test/files/docs/a.txt"));
console.log("up4 wild:", p4.exec("https://x.test/files/docs/a.txt").pathname.groups["0"]);

// 2. Navigator / navigator
console.log("nav typeof:", typeof navigator, typeof Navigator);
console.log("nav ctor:", navigator.constructor === Navigator);
console.log("nav ua ok:", typeof navigator.userAgent === "string" && navigator.userAgent.length > 0);
console.log("nav instanceof:", navigator instanceof Navigator);
let navErr = "";
try { new Navigator(); } catch (e) { navErr = e.name; }
console.log("nav illegal ctor:", navErr);

// 3. CountQueuingStrategy & ByteLengthQueuingStrategy
const cqs = new CountQueuingStrategy({ highWaterMark: 4 });
console.log("cqs:", cqs.highWaterMark, cqs.size("anything"), Object.prototype.toString.call(cqs));

const bqs = new ByteLengthQueuingStrategy({ highWaterMark: 1024 });
console.log("bqs:", bqs.highWaterMark, bqs.size(new Uint8Array(16)), Object.prototype.toString.call(bqs));
