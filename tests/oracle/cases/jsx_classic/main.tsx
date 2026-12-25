/** @jsx h */
/** @jsxFrag Frag */

const Frag = 'frag';
const h = (type: string, props: object | null, ...children: unknown[]) => [type, props, children];
const same = <T,>(x: T): T => x;
const first = <T extends unknown[]>(xs: T) => xs[0];
const show = (node: unknown) => console.log(JSON.stringify(node));

show(<a href="x">{same<string>('y')}z</a>);
show(<>{first([<b />])}</>);
show(<ul>{...[0, 1].map((n) => <li key={String(n)}>{n}</li>)}</ul>);
