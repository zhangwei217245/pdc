import { spawn } from 'node:child_process';
import { MAX_DATA } from './handoff.mjs';

export function commandCodec(argv) {
  if (!Array.isArray(argv) || argv.length === 0 ||
      argv.some(value => typeof value !== 'string' || !value.length)) {
    throw new Error('codec command must be a nonempty JSON argv array');
  }
  // Deployment config supplies argv. The remote message never selects a path.
  return input => new Promise((resolve, reject) => {
    if (!Buffer.isBuffer(input) || input.length > MAX_DATA) {
      reject(new Error('codec input exceeds limit'));
      return;
    }
    const child = spawn(argv[0], argv.slice(1), { stdio: ['pipe', 'pipe', 'inherit'] });
    const chunks = [];
    let size = 0;
    const timeout = setTimeout(() => {
      child.kill('SIGKILL');
      reject(new Error('codec command timed out'));
    }, 10000);
    child.once('error', reject);
    child.stdin.once('error', reject);
    child.stdout.on('data', chunk => {
      size += chunk.length;
      if (size > MAX_DATA) {
        child.kill('SIGKILL');
        reject(new Error('codec output exceeds limit'));
      } else {
        chunks.push(chunk);
      }
    });
    child.once('close', code => {
      clearTimeout(timeout);
      if (code) reject(new Error('codec command failed'));
      else if (size <= MAX_DATA) resolve(Buffer.concat(chunks, size));
    });
    child.stdin.end(input);
  });
}
