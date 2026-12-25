// An error thrown in a file with a source map names the original position in
// its stack; a frame in a file without one keeps its own.
import { fail } from './source_map_stack/generated.js';

try {
  fail();
} catch (e) {
  const frames = e.stack.split('\n').map((line) => line.replaceAll('\\', '/'));
  console.log(e.message);
  console.log(frames[1].includes('source_map_stack/original.ts:10:5'));
  console.log(frames[2].includes('source_map_stack.js:6:'));
}
