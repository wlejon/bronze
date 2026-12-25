class Base {
  constructor(public name: string) {}
  hello(): string {
    return 'hello ' + this.name;
  }
}

export = Base;
