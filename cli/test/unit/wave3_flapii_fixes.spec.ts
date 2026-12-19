import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest';
import fs from 'node:fs';
import path from 'node:path';
import os from 'node:os';
import { fileURLToPath } from 'node:url';
import { execa } from 'execa';

const CLI_DIST_PATH = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../../dist/index.js');
import { renderCacheTable } from '../../src/lib/render';
import { handleError } from '../../src/lib/errors';
import { ProjectGenerator } from '../../src/commands/project/generators';
import { Console } from '../../src/lib/console';
import packageJson from '../../package.json';

describe('Wave 3 #280 flapii CLI unit RED/GREEN checks', () => {
  it('renderCacheTable reads schedule, table, and templateFile from server payload', () => {
    const lines: string[] = [];
    const spy = vi.spyOn(Console, 'info').mockImplementation((msg: string) => {
      lines.push(msg);
    });
    try {
      renderCacheTable({
        '/customers': {
          enabled: true,
          schedule: '6h',
          table: 'customers_cache',
          templateFile: 'customers_cache.sql',
        },
      });
    } finally {
      spy.mockRestore();
    }
    const output = lines.join('\n');
    expect(output).toContain('6h');
    expect(output).toContain('customers_cache');
    expect(output).toContain('customers_cache.sql');
    expect(output).not.toContain('N/A');
  });

  it('ProjectGenerator honors Commander options.examples=false (--no-examples) and defaults project-name to dir name', async () => {
    const root = fs.mkdtempSync(path.join(os.tmpdir(), 'flapii-proj-unit-'));
    const projectDir = path.join(root, 'orders-service');
    try {
      await ProjectGenerator.generateProject(projectDir, { examples: false } as any);
      expect(fs.existsSync(path.join(projectDir, 'flapi.yaml'))).toBe(true);
      expect(fs.existsSync(path.join(projectDir, '.gitignore'))).toBe(true);
      expect(fs.existsSync(path.join(projectDir, 'sqls', 'sample.yaml'))).toBe(false);
      expect(fs.existsSync(path.join(projectDir, 'sqls', 'sample.sql'))).toBe(false);
      expect(fs.existsSync(path.join(projectDir, 'data', 'sample.csv'))).toBe(false);

      const flapiYaml = fs.readFileSync(path.join(projectDir, 'flapi.yaml'), 'utf-8');
      expect(flapiYaml).toContain('project-name: orders-service');
    } finally {
      fs.rmSync(root, { recursive: true, force: true });
    }
  });

  it('handleError does not print duplicate HTTP Error: Error for network AggregateErrors', () => {
    const errs: string[] = [];
    const spy = vi.spyOn(Console, 'error').mockImplementation((msg: string) => {
      errs.push(msg);
    });
    const prevCode = process.exitCode;
    try {
      const agg = new AggregateError([new Error('connect ECONNREFUSED 127.0.0.1:59999')], '');
      const axiosLike: any = Object.assign(new Error('Error'), {
        isAxiosError: true,
        code: 'ECONNREFUSED',
        cause: agg,
        config: { baseURL: 'http://localhost:59999' },
      });
      handleError(axiosLike, { baseUrl: 'http://localhost:59999' });
    } finally {
      process.exitCode = prevCode;
      spy.mockRestore();
    }
    const combined = errs.join('\n');
    expect(combined).not.toContain('HTTP Error: Error');
    expect(combined).toContain('ECONNREFUSED');
  });

  it('reports current version instead of stale 26.6.13', () => {
    expect(packageJson.version).not.toBe('26.6.13');
    expect(packageJson.version).toBe('26.11.26');
  });

  it('project init --help omits unimplemented --ai and --advanced and invalid project name exits with code 3', async () => {
    const help = await execa('node', [CLI_DIST_PATH, 'project', 'init', '--help']);
    expect(help.stdout).not.toContain('--ai');
    expect(help.stdout).not.toContain('--advanced');

    const bad = await execa('node', [CLI_DIST_PATH, 'project', 'init', 'bad name with spaces', '--skip-validation'], {
      reject: false,
    });
    expect(bad.exitCode).toBe(3);
  });

  it('--quiet endpoints delete without --force prints error to stderr', async () => {
    const res = await execa('node', [CLI_DIST_PATH, '-q', 'endpoints', 'delete', '/nonexistent'], {
      reject: false,
    });
    expect(res.exitCode).toBe(1);
    expect(res.stderr.trim().length).toBeGreaterThan(0);
  });
});
