// How the names of a component's interface are spelled in JavaScript, and how
// an import's name finds what a program gave for it.

const camelNames = new Map();

// "get-random-u64" -> "getRandomU64"
export function camel(name) {
  let made = camelNames.get(name);
  if (made === undefined) {
    made = name
      .split('-')
      .map((word, i) => (i === 0 ? word.toLowerCase() : word[0].toUpperCase() + word.slice(1).toLowerCase()))
      .join('');
    camelNames.set(name, made);
  }
  return made;
}

// "input-stream" -> "InputStream"
export function pascal(name) {
  const made = camel(name);
  return made[0].toUpperCase() + made.slice(1);
}

// What a function's name says it is: { role, resource, name }, where the role
// is "function", "constructor", "method" or "static".
export function functionName(name) {
  if (name[0] !== '[') return { role: 'function', resource: null, name };
  const end = name.indexOf(']');
  const role = name.slice(1, end);
  const rest = name.slice(end + 1);
  if (role === 'constructor') return { role, resource: rest, name: null };
  const dot = rest.indexOf('.');
  if ((role !== 'method' && role !== 'static') || dot < 0) {
    throw new WebAssembly.CompileError(`component: unknown kind of function "${name}"`);
  }
  return { role, resource: rest.slice(0, dot), name: rest.slice(dot + 1) };
}

function splitVersion(name) {
  const at = name.lastIndexOf('@');
  return at <= 0 ? [name, null] : [name.slice(0, at), name.slice(at + 1)];
}

// Whether an interface of version `given` serves one asking for `wanted`: the
// same up to the first number that is not zero, as semantic versions have it.
function serves(given, wanted) {
  if (given === wanted) return true;
  if (/[-+]/.test(given + wanted)) return false;
  const a = given.split('.');
  const b = wanted.split('.');
  for (let i = 0; i < 3; i++) {
    if (a[i] !== b[i]) return false;
    if (a[i] !== '0') return true;
  }
  return true;
}

const has = (object, name) => object !== null && object !== undefined && Object.hasOwn(object, name);

// The import of that name, undefined when `imports` has none. An interface may
// be given with its version, with a compatible one, or without.
export function findImport(imports, name) {
  if (has(imports, name)) return imports[name];
  const [bare, version] = splitVersion(name);
  if (has(imports, bare)) return imports[bare];
  if (version !== null) {
    for (const key of Object.keys(imports)) {
      const [keyBare, keyVersion] = splitVersion(key);
      if (keyBare === bare && keyVersion !== null && serves(keyVersion, version)) return imports[key];
    }
  }
  return undefined;
}

// The value exported under an interface's name, whatever its version.
export function findExport(exported, bare) {
  for (const key of Object.keys(exported)) {
    if (splitVersion(key)[0] === bare) return exported[key];
  }
  return undefined;
}
