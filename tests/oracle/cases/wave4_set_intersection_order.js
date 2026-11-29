// ES2025 Set.prototype.intersection iteration order:
// - when this.size <= other.size, result preserves this's insertion order;
// - when this.size > other.size, result preserves other's iteration order.
console.log(String(Array.from(new Set([1, 2, 3]).intersection(new Set([3, 2])))));
console.log(String(Array.from(new Set([1, 2]).intersection(new Set([3, 2, 1])))));
console.log(String(Array.from(new Set([1, 2, 3]).intersection({
  size: 2,
  has: () => true,
  keys: () => [3, 2].values(),
}))));
console.log(String(Array.from(new Set([1, 2, 3, -0]).intersection(new Set([0, 2, 1])))));
const dupOther = { size: 2, has: () => true, keys: () => [3, 2, 3].values() };
console.log(String(Array.from(new Set([1, 2, 3]).intersection(dupOther))));
