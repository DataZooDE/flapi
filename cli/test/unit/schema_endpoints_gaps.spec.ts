import { describe, it, expect, vi, beforeEach, afterEach } from 'vitest';
import { Command } from 'commander';
import { registerSchemaCommands } from '../../src/commands/schema';
import type { FlapiiConfig } from '../../src/lib/types';
import { renderJson, renderTable } from '../../src/lib/render';
import { Console } from '../../src/lib/console';

const spinner = { succeed: vi.fn(), fail: vi.fn(), stop: vi.fn() };
const mockSpinner = vi.fn((_text?: unknown) => spinner);

vi.mock('../../src/lib/console', () => ({
  Console: {
    spinner: (text?: unknown) => mockSpinner(text),
    info: vi.fn(),
    warn: vi.fn(),
    error: vi.fn(),
    color: vi.fn((_, str) => str),
  },
}));

vi.mock('../../src/lib/render', () => ({
  renderJson: vi.fn(),
  renderTable: vi.fn(),
}));

describe('schema command gaps', () => {
  const mockClient = {
    get: vi.fn(),
    post: vi.fn(),
  };

  let config: FlapiiConfig;
  let origExitCode: string | number | undefined;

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
    registerSchemaCommands(program, ctx);
    return program;
  };

  beforeEach(() => {
    origExitCode = process.exitCode ?? undefined;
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
    mockSpinner.mockClear();
    spinner.succeed.mockReset();
    spinner.fail.mockReset();
    spinner.stop.mockReset();
    vi.mocked(Console.info).mockReset();
    vi.mocked(Console.warn).mockReset();
    vi.mocked(Console.error).mockReset();
    vi.mocked(renderJson).mockReset();
    vi.mocked(renderTable).mockReset();
  });

  afterEach(() => {
    process.exitCode = origExitCode;
  });

  describe('schema get', () => {
    it('renders JSON error payload and exits 1 when server returns .error in json mode', async () => {
      const errorPayload = { error: 'Catalog not found: missing_db' };
      mockClient.get.mockResolvedValue({ data: errorPayload });

      await makeProgram().parseAsync(['node', 'test', 'schema', 'get', '--database', 'missing_db']);

      expect(mockClient.get).toHaveBeenCalledWith('/api/v1/_config/schema?database=missing_db');
      expect(mockSpinner).not.toHaveBeenCalled();
      expect(renderJson).toHaveBeenCalledTimes(1);
      expect(renderJson).toHaveBeenCalledWith(errorPayload);
      expect(Console.error).not.toHaveBeenCalled();
      expect(renderTable).not.toHaveBeenCalled();
      expect(process.exitCode).toBe(1);
    });

    it('prints clean error message and exits 1 when server returns .error in table mode', async () => {
      config.output = 'table';
      mockClient.get.mockResolvedValue({ data: { error: 'Connection unavailable' } });

      await makeProgram().parseAsync([
        'node',
        'test',
        'schema',
        'get',
        '--connection',
        'pg',
        '--table',
        'orders',
      ]);

      expect(mockClient.get).toHaveBeenCalledWith('/api/v1/_config/schema?connection=pg&table=orders');
      expect(Console.error).toHaveBeenCalledWith('Connection unavailable');
      expect(renderJson).not.toHaveBeenCalled();
      expect(renderTable).not.toHaveBeenCalled();
      expect(Console.info).not.toHaveBeenCalled();
      expect(process.exitCode).toBe(1);
    });

    it('renders nested schema columns in table mode', async () => {
      config.output = 'table';
      mockClient.get.mockResolvedValue({
        data: {
          main: {
            tables: {
              users: {
                columns: {
                  id: { type: 'INTEGER', nullable: false },
                  email: { type: 'VARCHAR', nullable: true },
                },
              },
              empty_tbl: {
                columns: {},
              },
            },
          },
        },
      });

      await makeProgram().parseAsync(['node', 'test', 'schema', 'get']);

      expect(renderTable).toHaveBeenCalledWith([
        { schema: 'main', table: 'users', column: 'id', type: 'INTEGER', nullable: 'NO' },
        { schema: 'main', table: 'users', column: 'email', type: 'VARCHAR', nullable: 'YES' },
        { schema: 'main', table: 'empty_tbl', column: '-', type: '-', nullable: '-' },
      ]);
      expect(process.exitCode).toBeUndefined();
    });

    it('fails spinner, handles error, and exits 1 when request rejects', async () => {
      config.output = 'table';
      mockClient.get.mockRejectedValue(new Error('network timeout'));

      await makeProgram().parseAsync(['node', 'test', 'schema', 'get']);

      expect(spinner.fail).toHaveBeenCalledTimes(1);
      expect(Console.error).toHaveBeenCalledWith('network timeout');
      expect(process.exitCode).toBe(1);
    });
  });

  describe('schema tables', () => {
    it('renders table names, connections, and columns in table mode', async () => {
      config.output = 'table';
      mockClient.get.mockResolvedValue({
        data: {
          tables: [
            {
              name: 'customers',
              connection: 'warehouse',
              columns: [
                { name: 'id', type: 'BIGINT' },
                { name: 'name', type: 'VARCHAR' },
              ],
            },
            {
              name: 'events',
              connection: 'lake',
            },
          ],
        },
      });

      await makeProgram().parseAsync(['node', 'test', 'schema', 'tables', '--connection', 'my conn']);

      expect(mockClient.get).toHaveBeenCalledWith('/api/v1/_config/schema?tables=true&connection=my%20conn');
      const output = vi.mocked(Console.info).mock.calls.map((c) => String(c[0])).join('\n');
      expect(output).toContain('customers');
      expect(output).toContain('Connection: warehouse');
      expect(output).toContain('Columns: 2');
      expect(output).toContain('- id: BIGINT');
      expect(output).toContain('- name: VARCHAR');
      expect(output).toContain('events');
      expect(output).toContain('Connection: lake');
      expect(process.exitCode).toBeUndefined();
    });

    it('prints "No tables found" when server returns an empty tables array in table mode', async () => {
      config.output = 'table';
      mockClient.get.mockResolvedValue({ data: { tables: [] } });

      await makeProgram().parseAsync(['node', 'test', 'schema', 'tables']);

      const output = vi.mocked(Console.info).mock.calls.map((c) => String(c[0])).join('\n');
      expect(output).toContain('No tables found');
      expect(process.exitCode).toBeUndefined();
    });

    it('prints "No tables found" when server response omits tables in table mode', async () => {
      config.output = 'table';
      mockClient.get.mockResolvedValue({ data: {} });

      await makeProgram().parseAsync(['node', 'test', 'schema', 'tables']);

      const output = vi.mocked(Console.info).mock.calls.map((c) => String(c[0])).join('\n');
      expect(output).toContain('No tables found');
      expect(process.exitCode).toBeUndefined();
    });

    it('renders raw JSON payload in json mode', async () => {
      const payload = {
        tables: [
          {
            name: 'orders',
            connection: 'main',
            columns: [{ name: 'total', type: 'DOUBLE' }],
          },
        ],
      };
      mockClient.get.mockResolvedValue({ data: payload });

      await makeProgram().parseAsync(['node', 'test', 'schema', 'tables']);

      expect(mockSpinner).not.toHaveBeenCalled();
      expect(renderJson).toHaveBeenCalledWith(payload);
      expect(Console.info).not.toHaveBeenCalled();
      expect(process.exitCode).toBeUndefined();
    });

    it('renders JSON error and exits 1 when server returns .error', async () => {
      const errPayload = { error: 'Schema cache unavailable' };
      mockClient.get.mockResolvedValue({ data: errPayload });

      await makeProgram().parseAsync(['node', 'test', 'schema', 'tables']);

      expect(renderJson).toHaveBeenCalledWith(errPayload);
      expect(process.exitCode).toBe(1);
    });
  });

  describe('schema refresh', () => {
    it('renders JSON response and skips spinner in json mode', async () => {
      const refreshResult = {
        connections_refreshed: 2,
        tables_discovered: 14,
        last_refresh: '2026-12-19T12:00:00Z',
      };
      mockClient.post.mockResolvedValue({ data: refreshResult });

      await makeProgram().parseAsync([
        'node',
        'test',
        'schema',
        'refresh',
        '--connection',
        'warehouse',
        '--force',
      ]);

      expect(mockClient.post).toHaveBeenCalledWith('/api/v1/_config/schema/refresh', {
        connection: 'warehouse',
        force: true,
      });
      expect(mockSpinner).not.toHaveBeenCalled();
      expect(renderJson).toHaveBeenCalledTimes(1);
      expect(renderJson).toHaveBeenCalledWith(refreshResult);
      expect(process.exitCode).toBeUndefined();
    });

    it('sends empty payload when no flags are provided and prints summary in table mode', async () => {
      config.output = 'table';
      mockClient.post.mockResolvedValue({
        data: {
          connections_refreshed: 1,
          tables_discovered: 5,
          last_refresh: '2026-12-19T12:00:00Z',
        },
      });

      await makeProgram().parseAsync(['node', 'test', 'schema', 'refresh']);

      expect(mockClient.post).toHaveBeenCalledWith('/api/v1/_config/schema/refresh', {});
      expect(spinner.succeed).toHaveBeenCalledTimes(1);
      const output = vi.mocked(Console.info).mock.calls.map((c) => String(c[0])).join('\n');
      expect(output).toContain('Connections refreshed: 1');
      expect(output).toContain('Tables discovered: 5');
      expect(output).toContain('Last refresh:');
      expect(process.exitCode).toBeUndefined();
    });

    it('handles error cleanly without spinner in json mode and exits 1', async () => {
      mockClient.post.mockRejectedValue(new Error('Refresh failed: locked'));

      await makeProgram().parseAsync(['node', 'test', 'schema', 'refresh']);

      expect(mockSpinner).not.toHaveBeenCalled();
      expect(spinner.fail).not.toHaveBeenCalled();
      expect(Console.error).toHaveBeenCalledWith('Refresh failed: locked');
      expect(process.exitCode).toBe(1);
    });

    it('fails spinner and exits 1 on refresh error in table mode', async () => {
      config.output = 'table';
      mockClient.post.mockRejectedValue(new Error('Backend down'));

      await makeProgram().parseAsync(['node', 'test', 'schema', 'refresh']);

      expect(spinner.fail).toHaveBeenCalledTimes(1);
      expect(Console.error).toHaveBeenCalledWith('Backend down');
      expect(process.exitCode).toBe(1);
    });
  });
});
