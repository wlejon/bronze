// Making an instance of a component: its definitions (binary.js) carried out in
// order, each adding to one of the index spaces that later ones name.

import { functionType, hostFunction, lift, lower } from './functions.js';
import { camel, findImport, functionName, pascal } from './names.js';
import { InstanceState, ResourceType } from './resources.js';
import {
  EnumType, FlagsType, HandleType, ListType, OptionType, PRIMITIVES, RecordType, ResultType, VariantType,
} from './values.js';

const linkError = (message) => {
  throw new WebAssembly.LinkError(`component: ${message}`);
};

// The index spaces of a component, or of a type that has some of its own.
class Scope {
  constructor(parent) {
    this.parent = parent;
    this.spaces = new Map();
  }
  add(sort, value) {
    const space = this.spaces.get(sort);
    if (space) space.push(value);
    else this.spaces.set(sort, [value]);
  }
  get(sort, index) {
    const space = this.spaces.get(sort);
    if (!space || index >= space.length) linkError(`there is no ${sort} ${index}`);
    return space[index];
  }
  outer(count) {
    let scope = this;
    for (let i = 0; i < count; i++) scope = scope?.parent;
    return scope ?? linkError('an alias of a component that is not around this one');
  }
}

// ---------------------------------------------------------------- Types

function makeType(described, scope, state) {
  const valueType = (of) => {
    if (typeof of === 'string') return PRIMITIVES[of];
    const found = scope.get('type', of);
    if (!found?.flat) linkError(`type ${of} is not of a value`);
    return found;
  };
  const optional = (of) => (of === null ? null : valueType(of));
  const named = (one) => ({ name: one.name, type: optional(one.type) });
  switch (described.kind) {
    case 'alias': return valueType(described.type);
    case 'record': return RecordType.of(described.fields.map(named));
    case 'variant': return new VariantType(described.cases.map(named));
    case 'list': return new ListType(valueType(described.element));
    case 'tuple': return new RecordType(null, described.types.map(valueType));
    case 'flags': return new FlagsType(described.names);
    case 'enum': return new EnumType(described.names);
    case 'option': return new OptionType(valueType(described.type));
    case 'result': return new ResultType(optional(described.ok), optional(described.err));
    case 'own':
    case 'borrow': {
      const resource = scope.get('type', described.resource);
      if (!(resource instanceof ResourceType)) linkError(`type ${described.resource} is not a resource`);
      return new HandleType(described.kind, resource);
    }
    case 'func':
      return functionType(described.params.map((param) => valueType(param.type)), optional(described.result));
    case 'resource': {
      const destructor = described.destructor === null ? null : scope.get('core func', described.destructor);
      return new ResourceType(state, destructor, null);
    }
    // Of an instance or a component: made again for each thing that has it.
    default: return { kind: described.kind, declarations: described.declarations, scope };
  }
}

function carryOutAlias(scope, one) {
  if (one.op === 'outer alias') {
    scope.add(one.sort, scope.outer(one.count).get(one.sort, one.index));
    return;
  }
  const item = scope.get('instance', one.instance).get(one.name);
  if (!item || item.sort !== one.sort) linkError(`the instance has no ${one.sort} "${one.name}"`);
  scope.add(one.sort, item.value);
}

// ---------------------------------------------------------------- What JavaScript gives

// The function of that name in a program's object for an interface.
function functionOf(host, name, type, path) {
  const where = `${path} "${name}"`;
  const { role, resource, name: own } = functionName(name);
  if (role === 'method') {
    const method = camel(own);
    return hostFunction(type, where, ([self, ...args]) => {
      if (typeof self[method] !== 'function') throw new TypeError(`${where}: the resource has no ${method}()`);
      return self[method](...args);
    });
  }
  if (role === 'function') {
    const key = typeof host[camel(own)] === 'function' ? camel(own) : own;
    if (typeof host[key] !== 'function') linkError(`the import ${where} is not a function`);
    return hostFunction(type, where, (args) => host[key](...args));
  }
  const cls = host[pascal(resource)];
  if (typeof cls !== 'function') linkError(`the import ${where} needs a class ${pascal(resource)}`);
  if (role === 'constructor') return hostFunction(type, where, (args) => new cls(...args));
  const method = camel(own);
  if (typeof cls[method] !== 'function') linkError(`the import ${where} is not a function`);
  return hostFunction(type, where, (args) => cls[method](...args));
}

// The item that a program's `host` object has for a name of the type described.
function bindToHost(name, described, scope, host, path) {
  const { sort } = described;
  switch (sort) {
    case 'type': {
      if (described.bound === 'eq') return { sort, value: scope.get('type', described.index) };
      return { sort, value: new ResourceType(null, null, host[pascal(name)] ?? null) };
    }
    case 'func':
      return { sort, value: functionOf(host, name, scope.get('type', described.index), path) };
    case 'instance': {
      const given = findImport(host, name) ?? host[camel(name)];
      if (given === undefined || given === null) linkError(`the import "${name}" was not given`);
      const type = scope.get('type', described.index);
      return { sort, value: instanceOfHost(type, given, `"${name}"`) };
    }
    default: {
      const given = findImport(host, name);
      if (given === undefined) linkError(`the import "${name}" was not given`);
      if (sort === 'component') return { sort, value: { component: given.parsed ?? given, scope: null } };
      return { sort, value: given };
    }
  }
}

// An instance, its exports' names to items, whose items are the members of an
// object of the program's.
function instanceOfHost(type, host, path) {
  const scope = new Scope(type.scope);
  const items = new Map();
  for (const one of type.declarations) {
    switch (one.op) {
      case 'core type': scope.add('core type', null); break;
      case 'type': scope.add('type', makeType(one.type, scope, null)); break;
      case 'alias':
      case 'outer alias': carryOutAlias(scope, one); break;
      case 'export': {
        const item = bindToHost(one.name, one.type, scope, host, path);
        scope.add(item.sort, item.value);
        items.set(one.name, item);
        break;
      }
      default: linkError(`unexpected ${one.op} in the type of an instance`);
    }
  }
  return items;
}

// ---------------------------------------------------------------- Instances

function readOptions(options, scope) {
  const optional = (sort, index) => (index === null ? null : scope.get(sort, index));
  return {
    encoding: options.encoding,
    memory: optional('core memory', options.memory),
    realloc: optional('core func', options.realloc),
    postReturn: optional('core func', options.postReturn),
  };
}

const itemsOf = (list, scope) =>
  new Map(list.map(({ name, sort, index }) => [name, { sort, value: scope.get(sort, index) }]));

// The exports, names to items, of a new instance. `give(name, type, scope)`
// answers the item of an import.
function makeInstance(component, parent, give, suspends) {
  const scope = new Scope(parent);
  const state = new InstanceState();
  const exported = new Map();

  const carryOut = {
    'core module': (one) => scope.add('core module', (one.module ??= new WebAssembly.Module(one.bytes))),
    'core type': () => scope.add('core type', null),
    'core instantiate': (one) => {
      const imports = {};
      for (const { name, index } of one.args) imports[name] = scope.get('core instance', index);
      const instance = new WebAssembly.Instance(scope.get('core module', one.module), imports);
      scope.add('core instance', instance.exports);
    },
    'core exports': (one) => {
      const made = {};
      for (const { name, sort, index } of one.items) made[name] = scope.get(sort, index);
      scope.add('core instance', made);
    },
    'core alias': (one) => {
      const made = scope.get('core instance', one.instance);
      if (!Object.hasOwn(made, one.name)) linkError(`the core instance has no export "${one.name}"`);
      scope.add(one.sort, made[one.name]);
    },
    component: (one) => scope.add('component', { component: one.component, scope }),
    instantiate: (one) => {
      const inner = scope.get('component', one.component);
      const args = itemsOf(one.args, scope);
      const giveInner = (name) => args.get(name) ?? linkError(`the import "${name}" was not given`);
      scope.add('instance', makeInstance(inner.component, inner.scope, giveInner, suspends));
    },
    exports: (one) => scope.add('instance', itemsOf(one.items, scope)),
    alias: (one) => carryOutAlias(scope, one),
    'outer alias': (one) => carryOutAlias(scope, one),
    type: (one) => scope.add('type', makeType(one.type, scope, state)),
    lift: (one) => {
      const type = scope.get('type', one.type);
      const made = lift(scope.get('core func', one.func), type, readOptions(one.options, scope), state, suspends);
      scope.add('func', made);
    },
    lower: (one) => {
      const made = lower(scope.get('func', one.func), readOptions(one.options, scope), state, suspends);
      scope.add('core func', made);
    },
    'resource.new': (one) => scope.add('core func', state.resourceNew(scope.get('type', one.type))),
    'resource.drop': (one) => scope.add('core func', state.resourceDrop(scope.get('type', one.type))),
    'resource.rep': (one) => scope.add('core func', state.resourceRep(scope.get('type', one.type))),
    import: (one) => {
      const item = give(one.name, one.type, scope);
      if (item.sort !== one.type.sort) linkError(`the import "${one.name}" is not a ${one.type.sort}`);
      scope.add(item.sort, item.value);
    },
    export: (one) => {
      const value = scope.get(one.sort, one.index);
      scope.add(one.sort, value);
      exported.set(one.name, { sort: one.sort, value });
    },
  };
  for (const one of component.definitions) carryOut[one.op](one);
  return exported;
}

// ---------------------------------------------------------------- What JavaScript is given

function defineMethod(target, name, func, isStatic) {
  const method = isStatic
    ? (...args) => func.call(args)
    : function (...args) {
      return func.call([this, ...args]);
    };
  Object.defineProperty(target, name, { value: method, writable: true, configurable: true });
}

// An object of the exports, with a class for each resource.
function exportsOf(items) {
  const made = {};
  for (const [name, { sort, value }] of items) {
    if (sort === 'type' && value instanceof ResourceType) {
      const cls = value.classNamed(pascal(name));
      if (cls) made[pascal(name)] = cls;
    }
  }
  for (const [name, { sort, value }] of items) {
    if (sort === 'instance') {
      made[name] = exportsOf(value);
    } else if (sort === 'core module' || sort === 'component') {
      made[name] = value;
    } else if (sort === 'func') {
      const { role, resource, name: own } = functionName(name);
      if (role === 'function') {
        made[camel(own)] = (...args) => value.call(args);
        continue;
      }
      const type = items.get(resource)?.value;
      // One that came from JavaScript has its functions already.
      if (!(type instanceof ResourceType) || !type.owner) continue;
      if (role === 'constructor') type.construct = (args) => value.call(args);
      else if (role === 'static') defineMethod(type.cls, camel(own), value, true);
      else defineMethod(type.cls.prototype, camel(own), value, false);
    }
  }
  return made;
}

// The JavaScript exports of a new instance of a component for which a program
// gives `imports`.
export function instantiateParsed(component, imports, suspends) {
  if (suspends && typeof WebAssembly.promising !== 'function') {
    throw new TypeError('{ suspends: true } needs WebAssembly.promising');
  }
  const give = (name, type, scope) => bindToHost(name, type, scope, imports, 'function');
  return exportsOf(makeInstance(component, null, give, suspends));
}
