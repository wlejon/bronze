// The module `bronze:decorators`: what a class the parser rewrote around its
// decorators (src/parse/parser_decorators.cpp) calls. JavaScript, compiled
// with the program that uses it like any other module of the graph.

#include "modules/decorator_runtime.h"

namespace bronze::modules {

std::string_view decoratorRuntimeSource() {
    static constexpr std::string_view kSource = R"JS(
function callable(f, what) {
    if (typeof f !== "function") throw new TypeError(what + " must be a function");
    return f;
}

export function toKey(key) {
    return typeof key === "symbol" ? key : `${key}`;
}

class DecoratedClass {
    constructor(decorators, name) {
        this.decorators = decorators;
        this.name = name;
        this.elements = [];
        this.instanceExtra = [];
        this.staticExtra = [];
        this.classExtra = [];
        this.result = undefined;
        this.metadata = undefined;
    }

    member(index, kind, isStatic, decorators, key, isPrivate) {
        this.elements[index] = {
            kind, isStatic, decorators, key, isPrivate,
            access: undefined, descriptor: undefined, initializers: [], extra: [],
        };
    }

    // A private element's accessors, and its functions when it has any.
    private(index, access, descriptor) {
        const element = this.elements[index];
        element.access = access;
        element.descriptor = descriptor;
    }

    current(index, slot) {
        return this.elements[index].descriptor[slot];
    }

    context(kind, extra) {
        const context = { kind, name: this.name, metadata: this.metadata };
        let open = true;
        context.addInitializer = function (initializer) {
            if (!open) {
                throw new TypeError("addInitializer called after the decorator returned");
            }
            extra.push(callable(initializer, "an initializer"));
        };
        return { context, close() { open = false; } };
    }

    decorate(cls, element) {
        const { kind, key, isStatic, isPrivate } = element;
        const home = isStatic ? cls : cls.prototype;
        const isField = kind === "field";
        const descriptor = isField
            ? undefined
            : isPrivate ? element.descriptor : Object.getOwnPropertyDescriptor(home, key);
        const slot = kind === "getter" ? "get" : kind === "setter" ? "set" : "value";
        const extra = isField || kind === "accessor"
            ? element.extra
            : isStatic ? this.staticExtra : this.instanceExtra;
        const readable = kind !== "setter";
        const writable = kind !== "method" && kind !== "getter";
        let access = element.access;
        if (access === undefined) {
            access = { has: (object) => key in object };
            if (readable) access.get = (object) => object[key];
            if (writable) access.set = (object, value) => { object[key] = value; };
        }
        for (let i = element.decorators.length - 1; i >= 0; --i) {
            const decorator = callable(element.decorators[i], "a decorator");
            const { context, close } = this.context(kind, extra);
            context.name = key;
            context.static = isStatic;
            context.private = isPrivate;
            context.access = access;
            const value = isField
                ? undefined
                : kind === "accessor"
                    ? { get: descriptor.get, set: descriptor.set }
                    : descriptor[slot];
            const result = decorator(value, context);
            close();
            if (result === undefined) continue;
            if (kind === "accessor") {
                if (result === null || typeof result !== "object") {
                    throw new TypeError("an accessor decorator must return an object or undefined");
                }
                if (result.get !== undefined) descriptor.get = callable(result.get, "get");
                if (result.set !== undefined) descriptor.set = callable(result.set, "set");
                if (result.init !== undefined) {
                    element.initializers.unshift(callable(result.init, "init"));
                }
            } else if (isField) {
                element.initializers.unshift(callable(result, "a field decorator's result"));
            } else {
                descriptor[slot] = callable(result, "a decorator's result");
            }
        }
        if (!isField && !isPrivate) Object.defineProperty(home, key, descriptor);
    }

    // The class exists and none of its static fields do yet.
    apply(cls) {
        const parent = Object.getPrototypeOf(cls);
        const inherited = parent === null ? undefined : parent[Symbol.metadata];
        this.metadata = Object.create(inherited === undefined ? null : inherited);
        const pass = (fields, statics) => {
            for (const element of this.elements) {
                if (element === undefined) continue;
                if ((element.kind === "field") === fields && element.isStatic === statics) {
                    this.decorate(cls, element);
                }
            }
        };
        pass(false, true);
        pass(false, false);
        pass(true, true);
        pass(true, false);

        let result = cls;
        for (let i = this.decorators.length - 1; i >= 0; --i) {
            const decorator = callable(this.decorators[i], "a decorator");
            const { context, close } = this.context("class", this.classExtra);
            const replaced = decorator(result, context);
            close();
            if (replaced !== undefined) {
                result = callable(replaced, "a class decorator's result");
            }
        }
        Object.defineProperty(result, Symbol.metadata, {
            value: this.metadata, writable: true, enumerable: true, configurable: true,
        });
        this.result = result;
        for (const initializer of this.staticExtra) initializer.call(result);
        return result;
    }

    init(index, self, value) {
        for (const initializer of this.elements[index].initializers) {
            value = initializer.call(self, value);
        }
        return value;
    }

    after(index, self) {
        for (const initializer of this.elements[index].extra) initializer.call(self);
    }

    start(self) {
        for (const initializer of this.instanceExtra) initializer.call(self);
    }

    finish() {
        for (const initializer of this.classExtra) initializer.call(this.result);
        return this.result;
    }
}

export function standard(decorators, name) {
    return new DecoratedClass(decorators, name);
}

// TypeScript's legacy decorators. Reflect.decorate and Reflect.metadata are
// the `reflect-metadata` package's, used when the program has loaded it.
export function decorate(decorators, target, key, isField) {
    let descriptor = isField ? undefined : Object.getOwnPropertyDescriptor(target, key);
    if (typeof Reflect.decorate === "function") {
        descriptor = Reflect.decorate(decorators, target, key, descriptor);
    } else {
        for (let i = decorators.length - 1; i >= 0; --i) {
            descriptor = decorators[i](target, key, descriptor) || descriptor;
        }
    }
    if (descriptor) Object.defineProperty(target, key, descriptor);
}

export function decorateClass(decorators, cls) {
    if (typeof Reflect.decorate === "function") return Reflect.decorate(decorators, cls);
    let result = cls;
    for (let i = decorators.length - 1; i >= 0; --i) {
        result = decorators[i](result) || result;
    }
    return result;
}

export function param(index, decorator) {
    return (target, key) => { decorator(target, key, index); };
}

export function metadata(key, value) {
    if (typeof Reflect.metadata === "function") return Reflect.metadata(key, value);
    return () => {};
}

// The constructor a declared type names, or Object when the name is only a
// type or its class has not been evaluated yet.
export function typeOf(read) {
    try {
        const value = read();
        return typeof value === "function" ? value : Object;
    } catch {
        return Object;
    }
}
)JS";
    return kSource;
}

}  // namespace bronze::modules
