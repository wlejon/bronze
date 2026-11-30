'use strict';

// 1. Short-circuit && / || branches & live boolean values
function shortCircuitScan(buf, len) {
    let chain = 8;
    let hits = 0;
    let keepFlag = false;
    for (let i = 1; i < len - 3; i++) {
        let a = buf[i];
        let b = buf[i + 1];
        if (a <= 200 && b !== a && --chain > 0 && a >= 10) {
            hits += a + b;
        }
        const live = (a < b && (b & 1) === 0);
        if (live) hits += 3;
        keepFlag = live || (a === 7);
    }
    return hits + (keepFlag ? 1 : 0);
}

function testShortCircuit() {
    const arr = new Uint8Array([5, 10, 25, 11, 200, 201, 7, 40, 41, 20, 30, 99, 100]);
    let nanFlag = false;
    const x = NaN;
    if ((x < 5 || x >= 5) && arr[0] > 0) nanFlag = true;
    console.log('sc:', shortCircuitScan(arr, arr.length), nanFlag);
}

// 2. Bare array OOB, negative index, hole, Array subclass, and hazard invalidation
function readElem(a, idx) {
    return a[idx];
}

function testOobArrays() {
    const arr = [10, 20, 30];
    const holey = new Array(5);
    holey[1] = 77;
    const empty = [];
    let oobOk = 0;
    for (let i = 0; i < 60; i++) {
        if (readElem(arr, 3) === undefined) oobOk++;
        if (readElem(arr, 10) === undefined) oobOk++;
        if (readElem(holey, 0) === undefined) oobOk++;
        if (readElem(empty, 0) === undefined) oobOk++;
    }
    const negBefore = readElem(arr, -1);

    class SubArr extends Array {}
    const sub = new SubArr(1, 2);
    SubArr.prototype[4] = 'sub_oob';
    const subVal = readElem(sub, 4);

    // Trigger array_index_hazard and verify hole + negative index fall back to prototype
    Object.prototype[2] = 'proto2';
    Object.prototype['-1'] = 'neg_proto';
    const holeAfter = readElem(holey, 2);
    const negAfter = readElem(arr, -1);
    delete Object.prototype[2];
    delete Object.prototype['-1'];

    console.log('oob:', oobOk, negBefore, subVal, holeAfter, negAfter);
}

// 3. String concats & builders under GC pressure
function testStrings() {
    const parts = ['alpha', '', 'x', 'beta_0123456789_0123456789', '\u2603'];
    let acc = '';
    for (let i = 0; i < 120; i++) {
        const a = parts[i % parts.length];
        const b = parts[(i + 1) % parts.length];
        const s1 = '' + a;
        const s2 = a + '';
        const s3 = a + b + i;
        const s4 = i + ':' + a + '-' + b;
        acc = (acc.length > 80) ? s4 : (acc + '|' + s1 + s2 + s3);
    }
    console.log('str:', acc.length, acc.slice(0, 32), acc.slice(-24));
}

// 4. Function.prototype.apply with holes, index hazard, and custom-proto Array subclass
function sumApply(a, b, c) {
    const tmp = { x: 1 };
    return (this && this.off ? this.off : 0) + (a || 0) + (b || 0) * 2 + (c || 0) * 3 + tmp.x - 1;
}

function testApplyHazard() {
    const holey = new Array(3);
    holey[0] = 5;
    holey[2] = 7;
    const clearVal = sumApply.apply({ off: 10 }, holey);

    Object.prototype[1] = 100;
    const hazardVal = sumApply.apply({ off: 10 }, holey);
    delete Object.prototype[1];

    class CustomArr extends Array {}
    CustomArr.prototype[1] = 50;
    const subArr = new CustomArr(3);
    subArr[0] = 5;
    subArr[2] = 7;
    const subVal = sumApply.apply({ off: 10 }, subArr);

    console.log('apply:', clearVal, hazardVal, subVal);
}

testShortCircuit();
testOobArrays();
testStrings();
testApplyHazard();
