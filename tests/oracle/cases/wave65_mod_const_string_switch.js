function classifyVar(x) {
  if (x === Ar) return "sentinel";
  switch (x) {
    case V:
      return x === V ? "v-same" : "v-diff";
    case B:
      return "fill";
    case "lit":
      return "lit";
    default:
      return "default";
  }
}

function classifySingle(x) {
  return x === K ? "k" : "other";
}

function checkPreInit() {
  const dynMatch = ["ar", "ray"].join("");
  const dynMiss = ["zz", "z1"].join("");
  return [
    classifyVar(undefined),
    classifyVar(42),
    classifyVar(dynMatch),
    classifyVar(dynMiss),
    classifyVar(NaN),
    classifyVar(-0),
    classifyVar(null),
    classifySingle(undefined),
    classifySingle("string"),
    classifySingle(["str", "ing"].join("")),
  ].join("|");
}

const preInit = checkPreInit();

var V = "array";
var B = "fill";
var K = "string";
var Ar = {};

const CK = "group";
const CL = "align";
const CS = "trim";

function classifyConst(x) {
  switch (x) {
    case CK:
      return "c-group";
    case CL:
      return "c-align";
    default:
      return "c-default";
  }
}

function checkConstSingle(x) {
  return CS === x;
}

function makeDyn(a, b) {
  return a + b;
}

var M = "a";
M = 0;

var S = "init";
{
  let y = 1;
  S = 0;
  void y;
}

const dynV = makeDyn("ar", "ray");
const dynB = makeDyn("fi", "ll");
const dynK = makeDyn("str", "ing");
const dynCK = makeDyn("gro", "up");
const dynCS = makeDyn("tr", "im");
const dynMiss = makeDyn("no", "match");

const out = [
  preInit,
  classifyVar("array"),
  classifyVar(dynV),
  classifyVar("fill"),
  classifyVar(dynB),
  classifyVar("lit"),
  classifyVar(dynMiss),
  classifyVar(Ar),
  classifyVar({}),
  classifyVar(undefined),
  classifyVar(null),
  classifyVar(NaN),
  classifyVar(-0),
  classifyVar(0),
  classifyVar(false),
  classifyVar(true),
  classifyVar(1n),
  classifySingle("string"),
  classifySingle(dynK),
  classifySingle(dynMiss),
  classifySingle(undefined),
  classifySingle(NaN),
  classifySingle(-0),
  classifyConst("group"),
  classifyConst(dynCK),
  classifyConst("align"),
  classifyConst(dynMiss),
  classifyConst(undefined),
  classifyConst(NaN),
  classifyConst(-0),
  checkConstSingle("trim"),
  checkConstSingle(dynCS),
  checkConstSingle(dynMiss),
  checkConstSingle(undefined),
  checkConstSingle(NaN),
  M === -0,
  M === +0,
  M === NaN,
  M === "a",
  S === -0,
  S === +0,
  S === NaN,
  S === "init",
];

console.log(out.join(","));
