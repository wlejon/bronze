// Functions across a component's edge: `canon lift`, which makes a core
// function one of the component's, and `canon lower`, the reverse.
//
// Between the two a function is { type: { params, result }, call(args) } on
// JavaScript's values. One whose result is a result<T, E> returns the T and
// throws the E: a ComponentError from a component, and from JavaScript an
// object with a `payload`, or any value that is not an Error.
//
// With `suspends`, a call may wait: a host function may answer with a promise,
// the component's stack is set aside until it settles (WebAssembly.Suspending),
// and every function a component exports answers with a promise.

import { Call } from './resources.js';
import { ComponentError, RecordType, trap } from './values.js';

const MAX_FLAT_PARAMS = 16;

const isPromise = (value) => typeof value?.then === 'function';

const hasPayload = (error) => error !== null && typeof error === 'object' && Object.hasOwn(error, 'payload');

export function functionType(params, result) {
  return { kind: 'func', params: new RecordType(null, params), result };
}

// `method` says what it is called as, for its errors.
export function hostFunction(type, name, method) {
  return { type, name, host: true, call: method };
}

// ---------------------------------------------------------------- Lift

export function lift(func, type, options, state, suspends) {
  const { params, result } = type;
  const spilled = params.flat.length > MAX_FLAT_PARAMS;
  const inMemory = result !== null && result.flat.length > 1;
  const core = suspends ? WebAssembly.promising(func) : func;

  const enter = (call, args) => {
    if (state.dead) trap('the component instance trapped earlier and cannot be called');
    if (state.busy) trap('the component instance is already running a call');
    state.busy = true;
    state.mayLeave = false;
    try {
      if (!spilled) {
        const flat = [];
        params.lower(call, args, flat);
        return flat;
      }
      const at = call.allocate(params.align, params.size);
      params.store(call, args, at);
      return [at];
    } catch (error) {
      state.busy = false;
      throw error;
    } finally {
      state.mayLeave = true;
    }
  };

  // Takes the result out of the memory, lets the component free it, and gives
  // it to JavaScript.
  const leave = (call, raw) => {
    let value;
    try {
      if (inMemory) {
        const at = raw >>> 0;
        call.require(at, result.size, result.align);
        value = result.load(call, at);
      } else if (result) {
        value = result.lift(call, [raw], 0);
      }
      if (options.postReturn) {
        state.mayLeave = false;
        options.postReturn(...(result && result.flat.length !== 0 ? [raw] : []));
        state.mayLeave = true;
      }
      if (call.borrows !== 0) trap('the component kept a resource it was only lent');
    } catch (error) {
      state.dead = true;
      throw error;
    } finally {
      state.busy = false;
    }
    if (result?.kind !== 'result') return value;
    if (value.tag === 'err') throw new ComponentError(value.val);
    return value.val;
  };
  const failed = (error) => {
    state.dead = true;
    state.busy = false;
    throw error;
  };

  const call = (args) => {
    const across = new Call(state, options);
    const flat = enter(across, args);
    let raw;
    try {
      raw = core(...flat);
    } catch (error) {
      return failed(error);
    }
    return suspends ? raw.then((settled) => leave(across, settled), failed) : leave(across, raw);
  };
  return {
    type,
    call: suspends ? async (args) => call(args) : call,
  };
}

// ---------------------------------------------------------------- Lower

export function lower(func, options, state, suspends) {
  const { params, result } = func.type;
  const spilled = params.flat.length > MAX_FLAT_PARAMS;
  const inMemory = result !== null && result.flat.length > 1;
  const resultAt = spilled ? 1 : params.flat.length;
  const isResult = result?.kind === 'result';

  const finish = (call, value, core) => {
    if (!result) return undefined;
    state.mayLeave = false;
    try {
      if (inMemory) {
        const at = core[resultAt] >>> 0;
        call.require(at, result.size, result.align);
        result.store(call, value, at);
        return undefined;
      }
      const flat = [];
      result.lower(call, value, flat);
      return flat[0];
    } finally {
      state.mayLeave = true;
    }
  };
  const answered = (call, value, core) => {
    call.release();
    return finish(call, isResult ? { tag: 'ok', val: value } : value, core);
  };
  // An error the interface has a place for is the component's to deal with;
  // any other goes through it to whoever called.
  const thrown = (call, error, core) => {
    call.release();
    if (!isResult || (error instanceof Error && !hasPayload(error))) throw error;
    return finish(call, { tag: 'err', val: hasPayload(error) ? error.payload : error }, core);
  };

  const lowered = (...core) => {
    if (!state.mayLeave) trap('a function called where its component may not be left');
    const call = new Call(state, options);
    let args;
    if (spilled) {
      const at = core[0] >>> 0;
      call.require(at, params.size, params.align);
      args = params.load(call, at);
    } else {
      args = params.lift(call, core, 0);
    }
    let value;
    try {
      value = func.call(args);
    } catch (error) {
      return thrown(call, error, core);
    }
    if (isPromise(value)) {
      if (!suspends) {
        call.release();
        throw new TypeError(`${func.name ?? 'an import'} answered with a promise, for which the component must be `
          + 'instantiated with { suspends: true }');
      }
      return value.then((settled) => answered(call, settled, core), (error) => thrown(call, error, core));
    }
    return answered(call, value, core);
  };
  return suspends ? new WebAssembly.Suspending(lowered) : lowered;
}
