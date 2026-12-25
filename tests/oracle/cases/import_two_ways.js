// One file imported as several kinds of module: each is a module of its own.
import data from './import_two_ways/data.json' with { type: 'json' };
import text from './import_two_ways/data.json' with { type: 'text' };
import bytes from './import_two_ways/data.json' with { type: 'bytes' };
import { value } from './import_two_ways/code.js';
import source from './import_two_ways/code.js' with { type: 'text' };

console.log(data.a, text.trim());
console.log(bytes.length === text.length, bytes[0], JSON.parse(text).a === data.a);
console.log(value, source.trim());
