import type { Command } from 'commander';
import type { CliContext } from '../../lib/types';
import { Console } from '../../lib/console';
import { handleError } from '../../lib/errors';
import { renderJson, renderConfigJson, renderEndpointsTable, renderEndpointTable } from '../../lib/render';
import { buildEndpointUrl } from '../../lib/url';
import { applyOutputOverride } from '../../lib/options';
import { resolvePayload, withPayloadOptions } from '../payload';
import { validateEndpointConfig, reloadEndpointConfig, reloadEndpointFile } from '../../lib/validation';
import { registerWizardCommand } from './wizard';
import chalk from 'chalk';
import * as fs from 'node:fs/promises';
import * as nodePath from 'node:path';
import { dump as dumpYaml } from 'js-yaml';

export function registerEndpointCommands(program: Command, ctx: CliContext) {
  const endpoints = program
    .command('endpoints')
    .description('Endpoint management commands');

  endpoints
    .command('list')
    .description('List all endpoints')
    .option('--output <format>', 'Output format: json or table')
    .action(async (options: { output?: 'json' | 'table' }) => {
      const spinner = Console.spinner('Fetching endpoints...');
      try {
        const response = await ctx.client.get('/api/v1/_config/endpoints');
        spinner.succeed(chalk.green('✓ Endpoints retrieved'));
        const payload = response.data;
        const resolved = applyOutputOverride(ctx.config, options.output);
        if (resolved.output === 'json') {
          renderConfigJson(payload, resolved.jsonStyle, 'keyed');
        } else {
          renderEndpointsTable(payload);
        }
      } catch (error) {
        spinner.fail(chalk.red('✗ Failed to fetch endpoints'));
        handleError(error, ctx.config);
        process.exitCode = 1;
      }
    });

  endpoints
    .command('get <path>')
    .option('--method <method>', 'HTTP method, when several endpoints share the path (GET + POST /orders)')
    .description('Get endpoint configuration')
    .option('--output <format>', 'Output format: json or table')
    .action(async (path: string, options: { method?: string; output?: 'json' | 'table' }) => {
      const spinner = Console.spinner(`Fetching endpoint ${path}...`);
      try {
        const endpointUrl = buildEndpointUrl(path, '', options.method);
        const response = await ctx.client.get(endpointUrl);
        spinner.succeed(chalk.green(`✓ Endpoint ${path} retrieved`));
        const payload = response.data;
        const resolved = applyOutputOverride(ctx.config, options.output);
        if (resolved.output === 'json') {
          renderConfigJson(payload, resolved.jsonStyle, 'document');
        } else {
          renderEndpointTable(payload);
        }
      } catch (error) {
        spinner.fail(chalk.red(`✗ Failed to fetch endpoint ${path}`));
        handleError(error, ctx.config);
        process.exitCode = 1;
      }
    });

  endpoints
    .command('parameters <path>')
    .option('--method <method>', 'HTTP method, when several endpoints share the path (GET + POST /orders)')
    .description('Get parameter definitions for an endpoint')
    .option('--output <format>', 'Output format: json or table')
    .action(async (path: string, options: { method?: string; output?: 'json' | 'table' }) => {
      const spinner = Console.spinner(`Fetching parameters for ${path}...`);
      try {
        const endpointUrl = buildEndpointUrl(path, 'parameters', options.method);
        const response = await ctx.client.get(endpointUrl);
        spinner.succeed(chalk.green(`✓ Parameters for ${path} retrieved`));
        const data = response.data;
        const resolved = applyOutputOverride(ctx.config, options.output);
        if (resolved.output === 'json') {
          renderJson(data);
        } else {
          Console.info(chalk.cyan(`\n🔧 Parameters: ${path}`));
          Console.info(chalk.gray('═'.repeat(60)));
          const params = Array.isArray(data?.parameters) ? data.parameters : [];
          if (params.length === 0) {
            Console.info(chalk.gray('No parameters defined'));
          } else {
            params.forEach((p: any) => {
              const req = p.required ? chalk.red('required') : chalk.gray('optional');
              Console.info(chalk.bold.blue(p.name) + chalk.gray(` (in: ${p.in})`) + ' ' + req);
              if (p.description) {
                Console.info(chalk.gray(`  ${p.description}`));
              }
            });
          }
        }
      } catch (error) {
        spinner.fail(chalk.red(`✗ Failed to fetch parameters for ${path}`));
        handleError(error, ctx.config);
        process.exitCode = 1;
      }
    });

  withPayloadOptions(
    endpoints
      .command('create')
      .description('Create a new endpoint')
      .option('--allow-missing-template', 'Create endpoint even if its SQL template file does not exist yet')
  )
    .action(async (options: { file?: string; stdin?: boolean; allowMissingTemplate?: boolean }) => {
      const spinner = Console.spinner('Creating endpoint...');
      try {
        const payload = await resolvePayload(options);
        let requestBody: unknown = payload;
        let headers: Record<string, string> | undefined;
        if (options.file && ['.yaml', '.yml'].includes(nodePath.extname(options.file).toLowerCase())) {
          requestBody = await fs.readFile(nodePath.resolve(options.file), 'utf-8');
          headers = { 'Content-Type': 'application/yaml' };
        }
        const response = await ctx.client.post('/api/v1/_config/endpoints', requestBody, headers ? { headers } : undefined);
        const warnings: string[] = Array.isArray(response.data?.warnings) ? response.data.warnings : [];
        const missingWarning = warnings.find((w) => w.includes('Template file does not exist'));
        if (missingWarning && !options.allowMissingTemplate) {
          const createdPath = response.data?.['url-path'] ?? response.data?.slug ?? response.data?.endpoint;
          const createdMethod = typeof (payload as Record<string, unknown>)?.method === 'string'
            ? String((payload as Record<string, unknown>).method)
            : undefined;
          if (createdPath) {
            try {
              await ctx.client.delete(buildEndpointUrl(String(createdPath), '', createdMethod));
            } catch (rollbackError) {
              const detail = rollbackError instanceof Error ? rollbackError.message : String(rollbackError);
              throw new Error(`${missingWarning} (rollback DELETE also failed: ${detail})`);
            }
          }
          throw new Error(missingWarning);
        }
        spinner.succeed(chalk.green('✓ Endpoint created successfully'));
        if (warnings.length > 0) {
          warnings.forEach((w) => Console.warn(w));
        }
      } catch (error) {
        spinner.fail(chalk.red('✗ Failed to create endpoint'));
        handleError(error, ctx.config);
        process.exitCode = 1;
      }
    });

  withPayloadOptions(
    endpoints
      .command('update <path>')
      .option('--method <method>', 'HTTP method, when several endpoints share the path (GET + POST /orders)')
      .description('Update an existing endpoint')
  )
    .action(async (path: string, options: { method?: string; file?: string; stdin?: boolean }) => {
      const spinner = Console.spinner(`Updating endpoint ${path}...`);
      try {
        const payload = await resolvePayload(options);
        let requestBody: unknown = payload;
        let headers: Record<string, string> | undefined;
        if (options.file && ['.yaml', '.yml'].includes(nodePath.extname(options.file).toLowerCase())) {
          requestBody = await fs.readFile(nodePath.resolve(options.file), 'utf-8');
          headers = { 'Content-Type': 'application/yaml' };
        }
        const endpointUrl = buildEndpointUrl(path, '', options.method);
        await ctx.client.put(endpointUrl, requestBody, headers ? { headers } : undefined);
        spinner.succeed(chalk.green(`✓ Endpoint ${path} updated successfully`));
      } catch (error) {
        spinner.fail(chalk.red(`✗ Failed to update endpoint ${path}`));
        handleError(error, ctx.config);
        process.exitCode = 1;
      }
    });

  endpoints
    .command('delete <path>')
    .option('--method <method>', 'HTTP method, when several endpoints share the path (GET + POST /orders)')
    .description('Delete an endpoint')
    .option('--force', 'Skip confirmation prompt')
    .action(async (path: string, options: { method?: string; force?: boolean }) => {
      if (!options.force && !ctx.config.yes) {
        Console.error(`Use --force or --yes to delete endpoint ${path}`);
        process.exitCode = 1;
        return;
      }

      const spinner = Console.spinner(`Deleting endpoint ${path}...`);
      try {
        const endpointUrl = buildEndpointUrl(path, '', options.method);
        await ctx.client.delete(endpointUrl);
        spinner.succeed(chalk.green(`✓ Endpoint ${path} deleted successfully`));
      } catch (error) {
        spinner.fail(chalk.red(`✗ Failed to delete endpoint ${path}`));
        handleError(error, ctx.config);
        process.exitCode = 1;
      }
    });

  endpoints
    .command('validate <path>')
    .description('Validate endpoint configuration YAML file')
    .option('-f, --file <file>', 'Path to YAML file to validate')
    .option('--method <method>', 'HTTP method, when several endpoints share the path (GET + POST /orders)')
    .option('--output <format>', 'Output format: json or table')
    .action(async (path: string, options: { file?: string; method?: string; output?: 'json' | 'table' }) => {
      const resolved = applyOutputOverride(ctx.config, options.output);
      const isJsonOutput = resolved.output === 'json';
      const spinner = isJsonOutput ? undefined : Console.spinner(`Validating endpoint ${path}...`);
      try {
        let yamlContent = '';

        if (options.file && options.file !== '-') {
          // Read YAML content from file
          yamlContent = await fs.readFile(options.file, 'utf-8');
        } else if (options.file === '-') {
          yamlContent = await new Promise((resolve) => {
            const chunks: Buffer[] = [];
            process.stdin.on('data', (chunk) => chunks.push(chunk));
            process.stdin.on('end', () => resolve(Buffer.concat(chunks).toString('utf-8')));
          });
        } else {
          if (!process.stdin.isTTY) {
            yamlContent = await new Promise((resolve) => {
              const chunks: Buffer[] = [];
              process.stdin.on('data', (chunk) => chunks.push(chunk));
              process.stdin.on('end', () => resolve(Buffer.concat(chunks).toString('utf-8')));
            });
          }
          if (yamlContent.trim().length === 0) {
            // Without --file and with empty/TTY stdin, fetch the live endpoint configuration
            const endpointUrl = buildEndpointUrl(path, '', options.method);
            const epRes = await ctx.client.get(endpointUrl);
            yamlContent = dumpYaml(epRes.data);
          }
        }

        if (yamlContent.trim().length === 0) {
          // Answered "valid: false" with no errors at all before.
          spinner?.fail(chalk.red(`✗ Endpoint ${path} is invalid`));
          Console.error('No YAML given: pass --file <path> or pipe the YAML on stdin');
          if (isJsonOutput) {
            renderJson({ valid: false, errors: ['No YAML given: pass --file <path> or pipe the YAML on stdin'], warnings: [] });
          }
          process.exitCode = 1;
          return;
        }

        const result = await validateEndpointConfig(ctx.client, path, yamlContent, options.method);

        if (isJsonOutput) {
          renderJson(result);
          if (!result.valid) {
            process.exitCode = 1;
          }
          return;
        }

        if (result.valid) {
          spinner?.succeed(chalk.green(`✓ Endpoint ${path} is valid`));
          if (result.warnings.length > 0) {
            Console.warn('Warnings:');
            result.warnings.forEach(w => Console.warn(`  - ${w}`));
          }
        } else {
          spinner?.fail(chalk.red(`✗ Endpoint ${path} is invalid`));
          Console.error('Errors:');
          result.errors.forEach(e => Console.error(`  - ${e}`));
          if (result.warnings.length > 0) {
            Console.warn('Warnings:');
            result.warnings.forEach(w => Console.warn(`  - ${w}`));
          }
          process.exitCode = 1;
        }
      } catch (error) {
        spinner?.fail(chalk.red(`✗ Failed to validate endpoint ${path}`));
        handleError(error, ctx.config);
        process.exitCode = 1;
      }
    });

  endpoints
    .command('reload [path]')
    .option('--method <method>', 'HTTP method, when several endpoints share the path (GET + POST /orders)')
    .option(
      '--file <yaml>',
      'Reload every endpoint this YAML declares - and LOAD it when it is new (a hand-written file in template.path)',
    )
    .description('Reload endpoint configuration from disk (by url-path, or by YAML file with --file)')
    .action(async (path: string | undefined, options: { method?: string; file?: string }) => {
      if (options.file) {
        const nodePath = await import('node:path');
        const file = nodePath.resolve(options.file);
        const spinner = Console.spinner(`Reloading ${file}...`);
        try {
          const result = await reloadEndpointFile(ctx.client, file);
          if (result.success) {
            spinner.succeed(chalk.green(`✓ ${result.message}`));
          } else {
            spinner.fail(chalk.red(`✗ ${result.message}`));
            process.exitCode = 1;
          }
        } catch (error) {
          spinner.fail(chalk.red(`✗ Failed to reload ${file}`));
          handleError(error, ctx.config);
          process.exitCode = 1;
        }
        return;
      }
      if (!path) {
        Console.error('Pass the endpoint path, or --file <yaml>');
        process.exitCode = 1;
        return;
      }
      const spinner = Console.spinner(`Reloading endpoint ${path}...`);
      try {
        const result = await reloadEndpointConfig(ctx.client, path, options.method);

        if (result.success) {
          spinner.succeed(chalk.green(`✓ ${result.message}`));
        } else {
          spinner.fail(chalk.red(`✗ ${result.message}`));
          process.exitCode = 1;
        }
      } catch (error) {
        spinner.fail(chalk.red(`✗ Failed to reload endpoint ${path}`));
        handleError(error, ctx.config);
        process.exitCode = 1;
      }
    });

  // Register wizard command
  registerWizardCommand(endpoints, ctx);
}

function ensurePayloadOptions() {
  // placeholder for shared payload validation hook if needed later
}

