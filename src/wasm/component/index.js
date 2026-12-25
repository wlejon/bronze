// WebAssembly components from JavaScript.
//
//   const { exports } = await instantiate(bytes, {
//     'wasi:cli/stdout': { getStdout: () => ... },
//     log: (text) => console.log(text),
//   });
//
// An interface is an object under its name, with its version or without; its
// functions and record fields are in camelCase and its resources are classes in
// PascalCase. values.js says what each type is in JavaScript.

import { isComponent, parseComponent } from './binary.js';
import { instantiateParsed } from './instance.js';

export { ComponentError } from './values.js';
export { isComponent } from './binary.js';

function bytesOf(source) {
  if (source instanceof ArrayBuffer) return new Uint8Array(source);
  if (ArrayBuffer.isView(source)) return new Uint8Array(source.buffer, source.byteOffset, source.byteLength);
  throw new TypeError('a component must be given as an ArrayBuffer or a view of one');
}

// Every core module in a component and in those inside it.
function* modulesOf(parsed) {
  for (const one of parsed.definitions) {
    if (one.op === 'core module') yield one;
    else if (one.op === 'component') yield* modulesOf(one.component);
  }
}

// A component read and compiled, of which any number of instances can be made.
export class Component {
  constructor(source) {
    this.parsed = parseComponent(bytesOf(source).slice());
  }

  static async compile(source) {
    const made = new Component(source);
    await Promise.all(Array.from(modulesOf(made.parsed), async (one) => {
      one.module = await WebAssembly.compile(one.bytes);
    }));
    return made;
  }
  static validate(source) {
    const bytes = bytesOf(source);
    if (!isComponent(bytes)) return false;
    try {
      return Array.from(modulesOf(parseComponent(bytes))).every((one) => WebAssembly.validate(one.bytes));
    } catch {
      return false;
    }
  }

  // [{ name, kind }]
  get imports() {
    return this.named('import', (one) => one.type.sort);
  }
  get exports() {
    return this.named('export', (one) => one.sort);
  }
  named(op, kindOf) {
    return this.parsed.definitions.filter((one) => one.op === op).map((one) => ({ name: one.name, kind: kindOf(one) }));
  }
}

function instanceOf(component, imports, options) {
  if (imports === null || typeof imports !== 'object') throw new TypeError('the imports must be an object');
  return { component, exports: instantiateParsed(component.parsed, imports, options.suspends === true) };
}

// { component, exports }. With `suspends` the functions given may answer with
// promises, and those exported do.
export async function instantiate(source, imports = {}, options = {}) {
  const component = source instanceof Component ? source : await Component.compile(source);
  return instanceOf(component, imports, options);
}
export function instantiateSync(source, imports = {}, options = {}) {
  return instanceOf(source instanceof Component ? source : new Component(source), imports, options);
}
