// import.meta's file names, in the program's entry.
console.log(import.meta.filename.endsWith('import_meta_paths.js'));
console.log(import.meta.filename.startsWith(import.meta.dirname));
console.log(import.meta.main);
console.log(import.meta.resolve('./other.js').endsWith('/cases/other.js'));
console.log(import.meta.resolve('./other.js').startsWith('file://'));
export {};
