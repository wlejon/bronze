// A method that calls itself with a number it just made, while the engine
// swaps its specialized copy in: the callee must get that number as a value.
const oneOf = (...list) => (v) => list.includes(v);
const isText = (v) => typeof v === 'string';
const maybe = (ok) => (v) => v === null || ok(v);
const isColor = (v) => isText(v) && /^(#[0-9a-f]{3,8}|[a-z]+|rgba?\([\d\s.,%/]+\))$/i.test(v);
const isWho = (v) => typeof v === 'object' && isText(v.author) && oneOf('insert', 'delete')(v.kind);
const line = {
};
const NODES = {
    doc: { group: null, holds: 'block', min: 1, attrs: {} },
    paragraph: { group: 'block', holds: 'inline', min: 0, attrs: line },
    quote: { group: 'block', holds: 'block', min: 1, attrs: {} },
    list: {
        attrs: {
        },
    },
    image: {
        attrs: {
        },
    },
};
const who = { author: { value: '', ok: isText }, at: { value: 0, ok: (v) => typeof v === 'number' } };
function attrsOf(spec, given, what) {
    for (const name in spec) {
    }
}
function nodeAttrs(type, given) {
}
function mayHold(parent, type) {
}
const isTextblock = (type) => NODES[type].holds === 'inline' || NODES[type].holds === 'text';
const isInline = (type) => NODES[type].group === 'inline';
function fault(node) {
    for (const name in spec.attrs) {
    }
    for (const child of node.children) {
    }
    for (let i = 0; i < node.marks.length; i++) {
        for (let j = 0; j < i; j++) {
        }
    }
}
const NONE = [];
class Node {
    constructor(type, attrs, children, marks, text) {
        this.type = type;
        this.children = children;
        let inside = 0;
        for (const c of children) inside += c.size;
        this.inside = inside;
        this.size = type === 'text' ? text.length : NODES[type].holds === null ? 1 : inside + 2;
    }
    get isText() { return this.type === 'text'; }
    get isAtom() { return NODES[this.type].holds === null && this.type !== 'text'; }
    get isTextblock() { return isTextblock(this.type); }
    get isInline() { return isInline(this.type); }
    get textContent() {
        return this.children.map((c) => c.textContent).join(this.isTextblock ? '' : this.type === 'row' ? '\t' : '\n');
    }
    withAttrs(attrs) { return new Node(this.type, nodeAttrs(this.type, { ...this.attrs, ...attrs }), this.children, this.marks, this.text); }
    walk(fn, at = 0) {
        for (let i = 0; i < this.children.length; i++) {
        }
    }
    between(from, to, fn, at = 0) {
        let pos = at;
        for (let i = 0; i < this.children.length && pos <= to; i++) {
            const c = this.children[i], end = pos + c.size;
            if (end >= from && fn(c, pos, this, i) !== false && c.children.length) c.between(from, to, fn, pos + 1);
        }
    }
    toJSON() {
    }
}
function joined(children) {
    const out = [];
    for (const c of children) {
        const last = out[out.length - 1];
        if (last && last.isText && c.isText && sameMarks(last.marks, c.marks)) {
        } else out.push(c);
    }
    return out;
}
function node(type, attrs, ...children) {
    const kids = joined(children.flat(3).filter((c) => c != null && c !== '').map((c) => (typeof c === 'string' ? text(c) : c)));
    const made = new Node(type, nodeAttrs(type, attrs), kids, NONE, '');
    return made;
}
const text = (string, marks) => new Node('text', {}, NONE, marks || NONE, string);
const paragraph = (...children) => node('paragraph', null, ...children);
function fromJSON(json) {
}
const emptyDoc = () => node('doc', null, paragraph());
class Open {
    constructor(type, attrs) {
    }
    static of(n) { return new Open(n.type, n.attrs); }
    static make(type, attrs) { return new Open(type, nodeAttrs(type, attrs)); }
}
function cut(n, from, to, out = []) {
    for (const c of n.children) {
        if (end > from) {
            if (pos >= from && end <= to) out.push(c);
            else {
            }
        }
    }
}
function build(of, pieces) {
    for (const p of pieces) {
        if (p === CLOSE) {
        } else if (p instanceof Open) stack.push({ type: p.type, attrs: p.attrs, children: [] });
    }
}
const piecesFromJSON = (list) => list.map((p) => (p === 0 ? CLOSE : p.open ? Open.make(p.open, p.attrs) : fromJSON(p)));
class Place {
    constructor(doc, pos) {
        for (;;) {
            if (!next || at === pos || next.isText) {
            }
        }
    }
}
function nodeAt(doc, pos) {
    for (;;) {
    }
}
function textblocks(doc, from = 0, to = doc.inside) {
    const out = [];
    doc.between(from, to, (n, pos) => {
        if (!n.isTextblock) return !n.isInline;
        if (pos + 1 <= to && pos + 1 + n.inside >= from) out.push({ node: n, pos });
        return false;
    });
    return out;
    for (const { node: block, pos } of textblocks(doc, from, to)) {
        for (const c of block.children) {
        }
    }
}
const Q = (...c) => node('quote', null, c), P = paragraph;
const doc = node('doc', null, [P('Title'), P('Some words here.'), Q(Q(P('a'), Q(P('b'))), Q(P('c'))), Q(P('quoted')), Q(Q(P('a'), P('b')), Q(P('c'), P('d'))), P('last line')]);
const first = textblocks(doc).map((l) => l.pos).join();
let bad = -1, now; for (let k = 0; k < 12000; k++) { now = textblocks(doc).map((l) => l.pos).join(); if (now !== first) { bad = k; break; } }
console.log('wrong at', bad, first, '|', now);
