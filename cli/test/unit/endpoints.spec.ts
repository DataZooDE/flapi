import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest';
import { Command } from 'commander';
import * as fs from 'node:fs/promises';
import * as os from 'node:os';
import * as path from 'node:path';
import { Readable } from 'node:stream';
import { registerEndpointCommands } from '../../src/commands/endpoints';
import { buildEndpointUrl } from '../../src/lib/url';
import type { FlapiiConfig } from '../../src/lib/types';
import { renderJson, renderConfigJson, renderEndpointsTable, renderEndpointTable } from '../../src/lib/render';
import { Console } from '../../src/lib/console';

const spinner = { succeed: vi.fn(), fail: vi.fn(), stop: vi.fn() };

vi.mock('../../src/lib/console', () => ({
  Console: {
    spinner: () => spinner,
    info: vi.fn(),
    warn: vi.fn(),
    error: vi.fn(),
    color: vi.fn((_, str) => str),
  },
}));

vi.mock('../../src/lib/render', () => ({
  renderJson: vi.fn(),
  renderConfigJson: vi.fn(),
  renderEndpointsTable: vi.fn(),
  renderEndpointTable: vi.fn(),
}));

describe('endpoints command', () => {
  const mockClient = {
    get: vi.fn(),
    post: vi.fn(),
    put: vi.fn(),
    delete: vi.fn(),
  };

  let config: FlapiiConfig;
  let tmpDir: string;
  let origExitCode: string | number | undefined;
  let origStdinDescriptor: PropertyDescriptor | undefined;

  const ctx = {
    get config() {
      return config;
    },
    get client() {
      return mockClient as any;
    },
  };

  const makeProgram = () => {
    const program = new Command();
    program.exitOverride();
    registerEndpointCommands(program, ctx);
    return program;
  };

  const stubStdin = (isTTY: boolean, chunks: Buffer[] = []) => {
    const fakeStdin = Readable.from(chunks) as NodeJS.ReadStream & { isTTY: boolean };
    fakeStdin.isTTY = isTTY;
    Object.defineProperty(process, 'stdin', {
      value: fakeStdin,
      configurable: true,
    });
  };

  beforeEach(async () => {
    origExitCode = process.exitCode ?? undefined;
    origStdinDescriptor = Object.getOwnPropertyDescriptor(process, 'stdin');
    process.exitCode = undefined;

    config = {
      baseUrl: 'http://localhost:8080',
      timeout: 10,
      retries: 2,
      verifyTls: true,
      output: 'json',
      jsonStyle: 'camel',
      debugHttp: false,
      quiet: false,
      yes: false,
    };

    mockClient.get.mockReset();
    mockClient.post.mockReset();
    mockClient.put.mockReset();
    mockClient.delete.mockReset();
    spinner.succeed.mockReset();
    spinner.fail.mockReset();
    spinner.stop.mockReset();
    vi.mocked(Console.info).mockReset();
    vi.mocked(Console.warn).mockReset();
    vi.mocked(Console.error).mockReset();
    vi.mocked(renderJson).mockReset();
    vi.mocked(renderConfigJson).mockReset();
    vi.mocked(renderEndpointsTable).mockReset();
    vi.mocked(renderEndpointTable).mockReset();

    tmpDir = await fs.mkdtemp(path.join(os.tmpdir(), 'flapii-endpoints-test-'));
  });

  afterEach(async () => {
    process.exitCode = origExitCode;
    if (origStdinDescriptor) {
      Object.defineProperty(process, 'stdin', origStdinDescriptor);
    }
    await fs.rm(tmpDir, { recursive: true, force: true });
  });

  it('registers list command that fetches endpoints', async () => {
    mockClient.get.mockResolvedValue({ data: {} });
    const program = makeProgram();

    await program.parseAsync(['node', 'test', 'endpoints', 'list']);

    expect(mockClient.get).toHaveBeenCalledWith('/api/v1/_config/endpoints');
  });

  it('registers get command that fetches a single endpoint', async () => {
    mockClient.get.mockResolvedValue({ data: { path: '/foo' } });
    const program = makeProgram();

    await program.parseAsync(['node', 'test', 'endpoints', 'get', '/foo']);

    expect(mockClient.get).toHaveBeenCalledWith(buildEndpointUrl('/foo'));
  });

  describe('create missing-template rollback', () => {
    const missingWarning = 'Template file does not exist: orders.sql';

    it('rolls back via DELETE when server warns of missing template', async () => {
      const yamlFile = path.join(tmpDir, 'orders.yaml');
      await fs.writeFile(yamlFile, 'url-path: /orders\nmethod: POST\ntemplate-source: orders.sql\n', 'utf-8');

      mockClient.post.mockResolvedValue({
        data: {
          'url-path': '/orders',
          warnings: [missingWarning],
        },
      });
      mockClient.delete.mockResolvedValue({ data: {} });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'create', '--file', yamlFile]);

      expect(mockClient.delete).toHaveBeenCalledTimes(1);
      expect(mockClient.delete).toHaveBeenCalledWith(buildEndpointUrl('/orders', '', 'POST'));
      expect(spinner.succeed).not.toHaveBeenCalled();
      expect(spinner.fail).toHaveBeenCalledTimes(1);
      expect(Console.error).toHaveBeenCalledWith(missingWarning);
      expect(process.exitCode).toBe(1);
    });

    it('uses slug fallback for rollback DELETE when url-path is absent', async () => {
      const jsonFile = path.join(tmpDir, 'orders.json');
      await fs.writeFile(jsonFile, JSON.stringify({ 'url-path': '/orders', 'template-source': 'orders.sql' }), 'utf-8');

      mockClient.post.mockResolvedValue({
        data: {
          slug: '/orders',
          warnings: [missingWarning],
        },
      });
      mockClient.delete.mockResolvedValue({ data: {} });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'create', '--file', jsonFile]);

      expect(mockClient.delete).toHaveBeenCalledWith(buildEndpointUrl('/orders', '', undefined));
      expect(process.exitCode).toBe(1);
    });

    it('reports rollback DELETE failure clearly and exits non-zero', async () => {
      const yamlFile = path.join(tmpDir, 'orders.yaml');
      await fs.writeFile(yamlFile, 'url-path: /orders\nmethod: GET\ntemplate-source: orders.sql\n', 'utf-8');

      mockClient.post.mockResolvedValue({
        data: {
          'url-path': '/orders',
          warnings: [missingWarning],
        },
      });
      mockClient.delete.mockRejectedValue(new Error('permission denied'));

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'create', '--file', yamlFile]);

      expect(mockClient.delete).toHaveBeenCalledWith(buildEndpointUrl('/orders', '', 'GET'));
      expect(spinner.succeed).not.toHaveBeenCalled();
      expect(spinner.fail).toHaveBeenCalledTimes(1);
      expect(Console.error).toHaveBeenCalledWith(
        expect.stringContaining(`${missingWarning} (rollback DELETE also failed: permission denied)`),
      );
      expect(process.exitCode).toBe(1);
    });

    it('formats non-Error rollback DELETE rejection and exits non-zero', async () => {
      const yamlFile = path.join(tmpDir, 'orders.yaml');
      await fs.writeFile(yamlFile, 'url-path: /orders\ntemplate-source: orders.sql\n', 'utf-8');

      mockClient.post.mockResolvedValue({
        data: {
          endpoint: '/orders',
          warnings: [missingWarning],
        },
      });
      mockClient.delete.mockRejectedValue('socket hang up');

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'create', '--file', yamlFile]);

      expect(mockClient.delete).toHaveBeenCalledWith(buildEndpointUrl('/orders', '', undefined));
      expect(Console.error).toHaveBeenCalledWith(
        expect.stringContaining(`${missingWarning} (rollback DELETE also failed: socket hang up)`),
      );
      expect(process.exitCode).toBe(1);
    });

    it('skips rollback DELETE when response has no path/slug/endpoint but still fails', async () => {
      const yamlFile = path.join(tmpDir, 'orders.yaml');
      await fs.writeFile(yamlFile, 'url-path: /orders\ntemplate-source: orders.sql\n', 'utf-8');

      mockClient.post.mockResolvedValue({
        data: { warnings: [missingWarning] },
      });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'create', '--file', yamlFile]);

      expect(mockClient.delete).not.toHaveBeenCalled();
      expect(Console.error).toHaveBeenCalledWith(missingWarning);
      expect(process.exitCode).toBe(1);
    });

    it('skips rollback and succeeds with warnings when --allow-missing-template is set', async () => {
      const yamlFile = path.join(tmpDir, 'orders.yaml');
      await fs.writeFile(yamlFile, 'url-path: /orders\ntemplate-source: orders.sql\n', 'utf-8');

      mockClient.post.mockResolvedValue({
        data: {
          'url-path': '/orders',
          warnings: [missingWarning, 'Other advisory warning'],
        },
      });

      await makeProgram().parseAsync([
        'node',
        'test',
        'endpoints',
        'create',
        '--file',
        yamlFile,
        '--allow-missing-template',
      ]);

      expect(mockClient.delete).not.toHaveBeenCalled();
      expect(spinner.succeed).toHaveBeenCalledTimes(1);
      expect(spinner.fail).not.toHaveBeenCalled();
      expect(Console.warn).toHaveBeenCalledWith(missingWarning);
      expect(Console.warn).toHaveBeenCalledWith('Other advisory warning');
      expect(Console.error).not.toHaveBeenCalled();
      expect(process.exitCode).toBeUndefined();
    });
  });

  describe('Content-Type handling on create and update', () => {
    it.each(['.yaml', '.yml', '.YAML'])('create sends raw YAML with Content-Type: application/yaml for %s files', async (ext) => {
      const rawYaml = `url-path: /items\nmethod: GET\n# preserve comment\n`;
      const file = path.join(tmpDir, `items${ext}`);
      await fs.writeFile(file, rawYaml, 'utf-8');
      mockClient.post.mockResolvedValue({ data: { 'url-path': '/items' } });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'create', '--file', file]);

      expect(mockClient.post).toHaveBeenCalledWith(
        '/api/v1/_config/endpoints',
        rawYaml,
        { headers: { 'Content-Type': 'application/yaml' } },
      );
      expect(process.exitCode).toBeUndefined();
    });

    it('create sends parsed JSON object without application/yaml header for .json files', async () => {
      const payload = { 'url-path': '/items', method: 'POST' };
      const file = path.join(tmpDir, 'items.json');
      await fs.writeFile(file, JSON.stringify(payload), 'utf-8');
      mockClient.post.mockResolvedValue({ data: { 'url-path': '/items' } });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'create', '--file', file]);

      expect(mockClient.post).toHaveBeenCalledWith('/api/v1/_config/endpoints', payload, undefined);
      expect(process.exitCode).toBeUndefined();
    });

    it.each(['.yaml', '.yml', '.YAML'])('update sends raw YAML with Content-Type: application/yaml for %s files', async (ext) => {
      const rawYaml = `url-path: /items\nmethod: PUT\n# keep comment\n`;
      const file = path.join(tmpDir, `items${ext}`);
      await fs.writeFile(file, rawYaml, 'utf-8');
      mockClient.put.mockResolvedValue({ data: {} });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'update', '/items', '--method', 'PUT', '--file', file]);

      expect(mockClient.put).toHaveBeenCalledWith(
        buildEndpointUrl('/items', '', 'PUT'),
        rawYaml,
        { headers: { 'Content-Type': 'application/yaml' } },
      );
      expect(process.exitCode).toBeUndefined();
    });

    it('update sends parsed JSON object without application/yaml header for .json files', async () => {
      const payload = { 'url-path': '/items', method: 'PUT' };
      const file = path.join(tmpDir, 'items.json');
      await fs.writeFile(file, JSON.stringify(payload), 'utf-8');
      mockClient.put.mockResolvedValue({ data: {} });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'update', '/items', '--file', file]);

      expect(mockClient.put).toHaveBeenCalledWith(buildEndpointUrl('/items'), payload, undefined);
      expect(process.exitCode).toBeUndefined();
    });
  });

  describe('validate stdin and output handling', () => {
    it('fetches live endpoint config when stdin is a TTY and no --file is given', async () => {
      stubStdin(true);
      mockClient.get.mockResolvedValue({ data: { 'url-path': '/orders', method: 'GET' } });
      mockClient.post.mockResolvedValue({ data: { valid: true, errors: [], warnings: [] } });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'validate', '/orders', '--method', 'GET']);

      expect(mockClient.get).toHaveBeenCalledWith(buildEndpointUrl('/orders', '', 'GET'));
      expect(mockClient.post).toHaveBeenCalledWith(
        buildEndpointUrl('/orders', 'validate', 'GET'),
        expect.stringContaining('url-path: /orders'),
        expect.objectContaining({ headers: { 'Content-Type': 'application/x-yaml' } }),
      );
      expect(renderJson).toHaveBeenCalledWith({ valid: true, errors: [], warnings: [] });
      expect(process.exitCode).toBeUndefined();
    });

    it('validates piped stdin directly without fetching live config when non-empty', async () => {
      const pipedYaml = 'url-path: /orders\nmethod: POST\n';
      stubStdin(false, [Buffer.from(pipedYaml)]);
      mockClient.post.mockResolvedValue({ data: { valid: true, errors: [], warnings: [] } });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'validate', '/orders']);

      expect(mockClient.get).not.toHaveBeenCalled();
      expect(mockClient.post).toHaveBeenCalledWith(
        buildEndpointUrl('/orders', 'validate'),
        pipedYaml,
        expect.objectContaining({ headers: { 'Content-Type': 'application/x-yaml' } }),
      );
      expect(renderJson).toHaveBeenCalledWith({ valid: true, errors: [], warnings: [] });
      expect(process.exitCode).toBeUndefined();
    });

    it('falls back to live endpoint config when piped stdin is empty and no --file is given', async () => {
      stubStdin(false, [Buffer.from('   \n')]);
      mockClient.get.mockResolvedValue({ data: { 'url-path': '/orders', method: 'GET' } });
      mockClient.post.mockResolvedValue({ data: { valid: true, errors: [], warnings: [] } });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'validate', '/orders']);

      expect(mockClient.get).toHaveBeenCalledWith(buildEndpointUrl('/orders'));
      expect(mockClient.post).toHaveBeenCalledTimes(1);
      expect(process.exitCode).toBeUndefined();
    });

    it('reads YAML from stdin when --file - is specified', async () => {
      const pipedYaml = 'url-path: /items\nmethod: GET\n';
      stubStdin(false, [Buffer.from('url-path: /items\n'), Buffer.from('method: GET\n')]);
      mockClient.post.mockResolvedValue({ data: { valid: true, errors: [], warnings: [] } });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'validate', '/items', '--file', '-']);

      expect(mockClient.get).not.toHaveBeenCalled();
      expect(mockClient.post).toHaveBeenCalledWith(
        buildEndpointUrl('/items', 'validate'),
        pipedYaml,
        expect.objectContaining({ headers: { 'Content-Type': 'application/x-yaml' } }),
      );
      expect(process.exitCode).toBeUndefined();
    });

    it('reports structured JSON error and exits 1 when --file - receives empty stdin', async () => {
      stubStdin(false, [Buffer.from('   \n')]);

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'validate', '/items', '--file', '-', '--output', 'json']);

      expect(mockClient.get).not.toHaveBeenCalled();
      expect(mockClient.post).not.toHaveBeenCalled();
      expect(Console.error).toHaveBeenCalledWith('No YAML given: pass --file <path> or pipe the YAML on stdin');
      expect(renderJson).toHaveBeenCalledWith({
        valid: false,
        errors: ['No YAML given: pass --file <path> or pipe the YAML on stdin'],
        warnings: [],
      });
      expect(process.exitCode).toBe(1);
    });

    it('reports table error and exits 1 when --file - receives empty stdin in table mode', async () => {
      config.output = 'table';
      stubStdin(false, []);

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'validate', '/items', '--file', '-']);

      expect(spinner.fail).toHaveBeenCalledTimes(1);
      expect(Console.error).toHaveBeenCalledWith('No YAML given: pass --file <path> or pipe the YAML on stdin');
      expect(renderJson).not.toHaveBeenCalled();
      expect(process.exitCode).toBe(1);
    });

    it('outputs structured JSON and exits 1 on validation failure with --output json', async () => {
      const yamlFile = path.join(tmpDir, 'bad.yaml');
      await fs.writeFile(yamlFile, 'url-path: /bad\n', 'utf-8');
      const invalidResult = {
        valid: false,
        errors: ['Missing required field: template-source'],
        warnings: ['Deprecated key'],
      };
      mockClient.post.mockResolvedValue({ data: invalidResult });

      await makeProgram().parseAsync([
        'node',
        'test',
        'endpoints',
        'validate',
        '/bad',
        '--file',
        yamlFile,
        '--output',
        'json',
      ]);

      expect(renderJson).toHaveBeenCalledTimes(1);
      expect(renderJson).toHaveBeenCalledWith(invalidResult);
      expect(Console.error).not.toHaveBeenCalled();
      expect(Console.warn).not.toHaveBeenCalled();
      expect(process.exitCode).toBe(1);
    });

    it('prints errors and warnings and exits 1 on validation failure in table mode', async () => {
      config.output = 'table';
      const yamlFile = path.join(tmpDir, 'bad.yaml');
      await fs.writeFile(yamlFile, 'url-path: /bad\n', 'utf-8');
      mockClient.post.mockResolvedValue({
        data: {
          valid: false,
          errors: ['Missing required field: template-source'],
          warnings: ['Deprecated key'],
        },
      });

      await makeProgram().parseAsync(['node', 'test', 'endpoints', 'validate', '/bad', '--file', yamlFile]);

      expect(spinner.fail).toHaveBeenCalledTimes(1);
      expect(Console.error).toHaveBeenCalledWith('Errors:');
      expect(Console.error).toHaveBeenCalledWith('  - Missing required field: template-source');
      expect(Console.warn).toHaveBeenCalledWith('Warnings:');
      expect(Console.warn).toHaveBeenCalledWith('  - Deprecated key');
      expect(renderJson).not.toHaveBeenCalled();
      expect(process.exitCode).toBe(1);
    });
  });
});

