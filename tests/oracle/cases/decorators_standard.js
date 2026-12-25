// The standard decorators: every kind of element, the order their expressions
// are evaluated and applied in, replacement, initializers and `accessor`.
const log = [];
function note(name) {
  log.push(name);
  return (value, context) => {
    log.push(name + ':' + context.kind + ':' + String(context.name));
  };
}
function twice(value) {
  return function (...args) {
    return value.call(this, ...args) * 2;
  };
}
const plus = (n) => () => (initial) => initial + n;
function bound(value, { addInitializer, name }) {
  addInitializer(function () {
    this[name] = this[name].bind(this);
  });
}
function sealed(cls, context) {
  context.addInitializer(function () {
    log.push('sealed ' + this.name);
  });
}
function tracked({ get, set }) {
  return {
    get() {
      return get.call(this) + 100;
    },
    set(v) {
      log.push('set ' + v);
      set.call(this, v);
    },
    init: (v) => v + 1,
  };
}

@note('class')
@sealed
class Point {
  @plus(10) x = 1;
  @tracked accessor y = 5;
  @twice area(k) {
    return this.x * k;
  }
  @bound self() {
    return this.x;
  }
  @note('static') static make() {
    return new Point();
  }
}

const p = Point.make();
console.log(p.x, p.y, p.area(3));
p.y = 7;
console.log(p.y);
const { self } = p;
console.log(self());
console.log(log.join(' | '));
