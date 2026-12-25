// Import attributes: a file imported as JSON, as text and as bytes, statically
// and by import().
import data from './import_attributes/data.json' with { type: 'json' };
import text from './import_attributes/note.txt' with { type: 'text' };
import bytes from './import_attributes/raw.txt' with { type: 'bytes' };

console.log(data.name, data.sizes.length);
console.log(text.trim());
console.log(bytes instanceof Uint8Array, bytes[0], bytes[4]);
import('./import_attributes/data.json', { with: { type: 'json' } }).then((ns) => {
  console.log(ns.default === data);
});
