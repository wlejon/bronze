// Math.sumPrecise: the exact sum, rounded once, through sums out of range on the way.
const s=a=>Math.sumPrecise(a), M=Number.MAX_VALUE, u=2**970;
console.log(s([1e308,1e308,-1e308]), s([M,M,-M]), s([M,u]), s([M,u,-1e-300]), s([-M,-u]), s([-M,-u,1e-300]), s([M,2**969]), s([M,M]), s([-M,-M,5]), s([M,M,-M,-M]), s([2**1023,2**1023,-(2**971)]), s([1e30,0.1,-1e30]), s([1,2**-53,2**-1074]), s([1,2**-53]), s([1+2**-52,2**-53]), s([1+2**-52,2**-53,-(2**-1074)]));
