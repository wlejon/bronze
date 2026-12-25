// What `bronze run` runs for a component: `componentHost` is what the command
// line says (cli/component_cmd.cpp).

import { Component } from './index.js';
import { runCommand } from './wasi/index.js';

const { WASI, bytes, args, env, preopens, ended, failed } = componentHost;

async function main() {
  return runCommand(new Component(bytes), { WASI, args, env, preopens });
}
main().then(ended, failed);
