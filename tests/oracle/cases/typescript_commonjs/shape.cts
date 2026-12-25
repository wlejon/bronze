import Base = require('./base.cts');
import type Missing = require('./types_only.cts');

class Shape extends Base {
  sides = 4;
}

export = {
  make: (name: string) => new Shape(name),
  Base,
};
