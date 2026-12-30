'use strict';
const fs = require('node:fs');
const path = require('node:path');
const {execFileSync} = require('node:child_process');
const env = process.env;
const prefix = path.dirname(path.dirname(process.execPath));
const headers = [env.AUK_NODE_INCLUDE, env.npm_config_nodedir && path.join(env.npm_config_nodedir, 'include/node'),
  path.join(prefix, 'include/node'), '/usr/include/node', '/usr/local/include/node']
  .find(p => p && fs.existsSync(path.join(p, 'node_api.h')));
if (!headers) throw new Error('Set AUK_NODE_INCLUDE to the directory containing node_api.h');
const sources = fs.readFileSync('engine/sources.txt','utf8').trim().split('\n');
const link = process.platform === 'darwin' ? ['-bundle', '-undefined', 'dynamic_lookup'] : ['-shared'];
execFileSync(env.CC || 'cc', [
  '-std=c17', '-fvisibility=hidden', '-DDUCKDB_C_API=', '-DAUK_AGENT', '-O2', '-pthread', '-fPIC',
  '-Icommon', '-Iengine/include', '-Iengine/src', '-Iengine/compat/duckdb', '-I'+headers,
  ...link, ...sources, 'common/bridge.c', 'native.c', '-lm', '-o', 'auk.node'
], {stdio:'inherit'});
