function dispatchOpcode(op, acc) {
  switch (op | 0) {
    case -2147483648:
      return (acc + 1) | 0;
    case -10:
      return (acc + 2) | 0;
    case -1:
      return (acc + 3) | 0;
    case 0:
      return (acc + 5) | 0;
    case 3:
      return (acc + 7) | 0;
    case 19:
      return (acc + 11) | 0;
    case 23:
      return (acc + 13) | 0;
    case 51:
      return (acc + 17) | 0;
    case 55:
      return (acc + 19) | 0;
    case 99:
      return (acc + 23) | 0;
    case 103:
      return (acc + 29) | 0;
    case 111:
      return (acc + 31) | 0;
    case 115:
    case 116:
      return (acc + 37) | 0;
    case 2147483647:
      return (acc + 41) | 0;
    default:
      return (acc ^ 1) | 0;
  }
}

const ops = [
  -2147483648, -10, -1, 0, 1, 3, 19, 23, 51, 55, 77, 99, 103, 111, 115, 116, 200, 2147483647,
];
let acc = 0;
for (let r = 0; r < 500; r++) {
  for (let i = 0; i < ops.length; i++) {
    acc = dispatchOpcode(ops[i], acc);
  }
}
console.log(acc);
