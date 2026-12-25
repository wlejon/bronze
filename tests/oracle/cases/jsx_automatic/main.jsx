/** @jsxImportSource tiny-jsx */

const Box = (props) => props;
const more = { id: 'm', children: 'lost' };
const show = (label, node) => console.log(label + ' ' + JSON.stringify(node));

show('text', <p>one &amp; two &#x41;</p>);
show('lines', <p>
  first
  second {'third'}
</p>);
show('none', <br />);
show('spread', <Box a="1" {...more} b>{1}</Box>);
show('key', <i key="k" x={2} />);
show('fragment', <><b /><b /></>);
show('names', <svg:g xlink:href="#a" data-n="&quot;" />);
