// Resources and the handles an instance holds of them.
//
// A resource is defined by a component, which knows one by an i32 of its own
// (its representation), or by JavaScript, where it is any object. A component's
// resource is seen in JavaScript as an object of a class made for it, and holds
// its i32; a JavaScript object is itself what a handle stands for.

import { trap } from './values.js';

export const DISPOSE = Symbol.dispose ?? Symbol.for('Symbol.dispose');

const OWN = Symbol('handle');

// What of the resources held by JavaScript was let go of without being
// disposed of.
const abandoned = typeof FinalizationRegistry === 'function'
  ? new FinalizationRegistry(({ resource, held }) => {
    if (held.live) resource.destroy(held.rep);
  })
  : null;

export class ResourceType {
  // `owner` is the instance that defines it, null for one of JavaScript's, of
  // which `cls` is the class if it has one.
  constructor(owner, destructor, cls) {
    this.kind = 'resource';
    this.owner = owner;
    this.destructor = destructor;
    this.cls = cls;
    this.construct = null;
  }

  // The class, of a component's resource made when it is first named; null for
  // one of JavaScript's that has none.
  classNamed(name) {
    if (this.cls || !this.owner) return this.cls;
    const resource = this;
    const made = {
      [name]: class {
        constructor(...args) {
          if (args[0] !== OWN) {
            if (!resource.construct) throw new TypeError(`${name} has no constructor`);
            return resource.construct(args);
          }
          this[OWN] = args[1];
        }
      },
    }[name];
    made.prototype[DISPOSE] = function () {
      const held = this[OWN];
      if (!held?.live || !held.owned) return;
      held.live = false;
      abandoned?.unregister(held);
      resource.destroy(held.rep);
    };
    this.cls = made;
    return made;
  }

  // The object in JavaScript for what a handle stood for.
  wrap(rep, owned) {
    if (!this.owner) return rep;
    const held = { rep, owned, live: true };
    const made = new (this.classNamed('Resource'))(OWN, held);
    if (owned) abandoned?.register(made, { resource: this, held }, held);
    return made;
  }
  // The other way. With `take` the object is given away, and is of no more use.
  unwrap(value, take) {
    if (!this.owner) {
      const isObject = (typeof value === 'object' && value !== null) || typeof value === 'function';
      if (!isObject || (typeof this.cls === 'function' && !(value instanceof this.cls))) {
        throw new TypeError(`expected a resource${this.cls ? ` of class ${this.cls.name}` : ''}`);
      }
      return value;
    }
    const held = this.cls && value instanceof this.cls ? value[OWN] : undefined;
    if (!held) throw new TypeError(`expected a resource${this.cls ? ` of class ${this.cls.name}` : ''}`);
    if (!held.live) throw new TypeError('the resource was given away or disposed of');
    if (take) {
      if (!held.owned) throw new TypeError('a resource that was only lent cannot be given away');
      held.live = false;
      abandoned?.unregister(held);
    }
    return held.rep;
  }
  // Ends a resource that nothing owns any more.
  destroy(rep) {
    if (this.owner) this.destructor?.(rep);
    else if (typeof rep[DISPOSE] === 'function') rep[DISPOSE]();
  }
}

// An instance's handles. The first is 1.
class HandleTable {
  constructor() {
    this.entries = [null];
    this.free = [];
  }
  add(entry) {
    const handle = this.free.pop();
    if (handle === undefined) return this.entries.push(entry) - 1;
    this.entries[handle] = entry;
    return handle;
  }
  get(handle, resource) {
    const entry = this.entries[handle];
    if (!entry) trap(`unknown handle ${handle}`);
    if (entry.resource !== resource) trap(`handle ${handle} is of another resource`);
    return entry;
  }
  remove(handle, resource) {
    const entry = this.get(handle, resource);
    if (entry.lent !== 0) trap(`handle ${handle} is lent`);
    this.entries[handle] = null;
    this.free.push(handle);
    return entry;
  }
}

// The part of an instance that its canonical functions work on.
export class InstanceState {
  constructor() {
    this.handles = new HandleTable();
    // What bars calls out while a value is put into its memory, and calls in
    // while one is running or after a trap.
    this.mayLeave = true;
    this.busy = false;
    this.dead = false;
  }

  // The canonical functions resource.new, resource.rep and resource.drop.
  resourceNew(resource) {
    return (rep) => this.handles.add({ resource, rep, owned: true, lent: 0, call: null });
  }
  resourceRep(resource) {
    return (handle) => this.handles.get(handle >>> 0, resource).rep;
  }
  resourceDrop(resource) {
    return (handle) => {
      if (!this.mayLeave) trap('a resource dropped where its component may not be left');
      const entry = this.handles.remove(handle >>> 0, resource);
      if (entry.owned) resource.destroy(entry.rep);
      else entry.call.borrows--;
    };
  }
}

// One call across a component's edge: the memory that its values are in, and
// what it lends until it ends.
export class Call {
  constructor(state, options) {
    this.state = state;
    this.encoding = options.encoding;
    this.memory = options.memory;
    this.realloc = options.realloc;
    this.buffer = null;
    this.cachedView = null;
    this.cachedBytes = null;
    this.lent = null;      // entries of the caller's table
    this.shown = null;     // objects made for what JavaScript was lent
    this.borrows = 0;      // handles lent to the callee and not dropped
  }

  // ------------------------------------------------------------ Memory

  refresh() {
    if (!this.memory) trap('the function has no memory for its values');
    const buffer = this.memory.buffer;
    if (buffer === this.buffer) return;
    this.buffer = buffer;
    this.cachedView = new DataView(buffer);
    this.cachedBytes = new Uint8Array(buffer);
  }
  get view() {
    this.refresh();
    return this.cachedView;
  }
  get bytes() {
    this.refresh();
    return this.cachedBytes;
  }
  // Traps unless so many bytes from there are the memory's.
  require(from, size, align) {
    if (from % align !== 0) trap(`the address ${from} is not aligned to ${align}`);
    if (from + size > this.bytes.length) trap(`the address ${from} is out of bounds`);
  }
  allocate(align, size) {
    if (!this.realloc) trap('the function has no allocator for its values');
    if (size > 0x7fffffff) trap('a value is too large for the memory');
    const from = this.realloc(0, 0, align, size) >>> 0;
    this.require(from, size, align);
    return from;
  }

  // ------------------------------------------------------------ Handles

  liftOwn(handle, resource) {
    const entry = this.state.handles.remove(handle, resource);
    if (!entry.owned) trap(`handle ${handle} is borrowed and cannot be given away`);
    return resource.wrap(entry.rep, true);
  }
  lowerOwn(value, resource) {
    return this.state.handles.add({ resource, rep: resource.unwrap(value, true), owned: true, lent: 0, call: null });
  }
  liftBorrow(handle, resource) {
    const entry = this.state.handles.get(handle, resource);
    entry.lent++;
    (this.lent ??= []).push(entry);
    const made = resource.wrap(entry.rep, false);
    if (resource.owner) (this.shown ??= []).push(made);
    return made;
  }
  lowerBorrow(value, resource) {
    const rep = resource.unwrap(value, false);
    // Its own component is given what it knows the resource by.
    if (resource.owner === this.state) return rep;
    this.borrows++;
    return this.state.handles.add({ resource, rep, owned: false, lent: 0, call: this });
  }

  // The end of a call out of the component: what it lent is its own again.
  release() {
    if (this.lent) for (const entry of this.lent) entry.lent--;
    if (this.shown) for (const made of this.shown) made[OWN].live = false;
    this.lent = null;
    this.shown = null;
  }
}
