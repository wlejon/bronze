export import shape = require('./shape.cts');
export import type Missing = require('./types_only.cts');

export function area(side: number): number {
  return side * shape.sides;
}

export const double = (n: number): number => n * 2;
