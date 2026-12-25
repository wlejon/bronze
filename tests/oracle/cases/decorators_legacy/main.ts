function column(name: string) {
  return (target: any, key: string) => {
    (target.columns ??= []).push(key + '=' + name);
  };
}
function logged(target: any, key: string, descriptor: PropertyDescriptor) {
  const inner = descriptor.value;
  descriptor.value = function (...args: any[]) {
    return key + '(' + inner.apply(this, args) + ')';
  };
}
function arg(target: any, key: string, index: number) {
  (target.args ??= []).push(key + '#' + index);
}
function named(label: string) {
  return (cls: any) => {
    cls.label = label;
  };
}

@named('models')
class Model {
  @column('ident') id: number = 3;
  @logged show(@arg a: string, b: string) {
    return a + b + this.id;
  }
}

const m = new Model();
console.log((m as any).columns.join(), (m as any).args.join(), (Model as any).label);
console.log(m.show('x', 'y'));

export {};
