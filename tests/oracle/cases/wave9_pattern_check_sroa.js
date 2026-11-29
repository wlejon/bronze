function add64(Ah, Al, Bh, Bl) {
  const l = (Al >>> 0) + (Bl >>> 0);
  return { h: (Ah + Bh + ((l / 4294967296) | 0)) | 0, l: l | 0 };
}

function runLoop(n) {
  let Eh = 0x510e527f | 0;
  let El = 0x9b05688c | 0;
  for (let i = 0; i < n; i++) {
    ({ h: Eh, l: El } = add64(Eh | 0, El | 0, (i * 2654435761) | 0, (i ^ 0x5bd1e995) | 0));
  }
  return (Eh >>> 0) + ":" + (El >>> 0);
}

console.log(runLoop(2500));

function checkNullish(v) {
  try {
    const { h, l } = v;
    return h + ":" + l;
  } catch (e) {
    return e.name;
  }
}

console.log(checkNullish(null));
console.log(checkNullish(undefined));
console.log(checkNullish({ h: 7, l: 9 }));
