import shape = require('./shape.cts');
import same from './shape.cts';
import Base = require('./base.cts');
import mixed = require('./mixed.mts');
import { twice } from './math.mts';

const s = shape.make('square');
console.log(s.hello(), s.sides);
console.log(shape === same, shape.Base === Base, s instanceof Base);
console.log(twice(21), mixed.four);
