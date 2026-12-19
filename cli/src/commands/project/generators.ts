import * as fs from 'node:fs/promises';
import * as path from 'node:path';
import { Console } from '../../lib/console';
import {
  ProjectInitOptions,
  ProjectInitResult,
  GeneratedProjectConfig,
} from '../../lib/types';
import { PROJECT_TEMPLATES, getDirectoriesToCreate } from './templates';
import chalk from 'chalk';
import { dump as dumpYaml, load as loadYaml } from 'js-yaml';

/**
 * Generate standard project structure and files
 */
export class ProjectGenerator {
  /**
   * Create project directory structure and files
   */
  static async generateProject(
    projectDir: string,
    options: ProjectInitOptions
  ): Promise<ProjectInitResult> {
    const result: ProjectInitResult = {
      projectDir,
      filesCreated: [],
      directoriesCreated: [],
      validationPassed: true,
      warnings: [],
    };

    try {
      // Create main project directory if needed
      if (projectDir !== '.') {
        try {
          await fs.mkdir(projectDir, { recursive: true });
          result.directoriesCreated.push(projectDir);
        } catch (error) {
          throw new Error(
            `Failed to create project directory: ${error instanceof Error ? error.message : String(error)}`
          );
        }
      }

      // Create subdirectories
      for (const dir of getDirectoriesToCreate()) {
        const dirPath = path.join(projectDir, dir);
        try {
          await fs.mkdir(dirPath, { recursive: true });
          result.directoriesCreated.push(dir);
        } catch (error) {
          throw new Error(`Failed to create directory ${dir}: ${error}`);
        }
      }

      if (result.directoriesCreated.length > 0) {
        Console.success('✅ Created directories');
      }

      // Create files from templates
      const skipExamples = options.examples === false || options.noExamples === true;
      const filesToCreate = skipExamples
        ? ['flapi.yaml', '.gitignore']
        : Object.keys(PROJECT_TEMPLATES);

      const defaultProjectName = path.basename(path.resolve(projectDir)) || 'my-flapi-project';

      for (const filePath of filesToCreate) {
        const fullPath = path.join(projectDir, filePath);
        let content = PROJECT_TEMPLATES[filePath as keyof typeof PROJECT_TEMPLATES];
        if (content && filePath === 'flapi.yaml') {
          const projectNameLine = dumpYaml({ 'project-name': defaultProjectName }, { lineWidth: -1 }).trim();
          content = content.replace(/^project-name:\s*my-flapi-project$/m, projectNameLine);
        }

        if (!content) {
          result.warnings.push(`Unknown template: ${filePath}`);
          continue;
        }

        // Check if file exists
        try {
          await fs.access(fullPath);

          if (options.force) {
            // Overwrite with --force flag
            await fs.writeFile(fullPath, content, 'utf-8');
            Console.success(`✅ Created ${path.basename(filePath)} (overwritten)`);
            result.filesCreated.push(filePath);
          } else {
            // Skip existing files
            Console.warn(`⏭️  ${path.basename(filePath)} already exists, skipping`);
            result.warnings.push(`${filePath} already exists`);
          }
        } catch {
          // File doesn't exist, create it
          try {
            await fs.writeFile(fullPath, content, 'utf-8');
            Console.success(`✅ Created ${path.basename(filePath)}`);
            result.filesCreated.push(filePath);
          } catch (error) {
            throw new Error(
              `Failed to create ${filePath}: ${error instanceof Error ? error.message : String(error)}`
            );
          }
        }
      }

      return result;
    } catch (error) {
      throw error;
    }
  }

  /**
   * Generate summary output with next steps
   */
  static displaySummary(
    projectDir: string,
    result: ProjectInitResult,
    config?: GeneratedProjectConfig
  ): void {
    const displayDir = projectDir === '.' ? 'current directory' : projectDir;

    const hasExamples = result.filesCreated.some((f) => f.includes('sample'));
    let summary = `Directory structure created:
${displayDir === 'current directory' ? '  (current directory)' : `  ${projectDir}/`}
  ├── flapi.yaml          (main configuration)
  ├── sqls/               (endpoint definitions)${hasExamples ? `
  │  ├── sample.yaml
  │  └── sample.sql` : ''}
  ├── data/               (data files)
  ├── common/             (shared configs)${hasExamples ? `
  │  ├── auth.yaml
  │  └── rate-limit.yaml` : ''}
  └── .gitignore`;

    if (config) {
      summary += `

Generated Configuration:
  Project: ${config.name}
  Description: ${config.description}`;

      if (config.connections.length > 0) {
        summary += `
  Connections: ${config.connections.map((c) => c.name).join(', ')}`;
      }

      if (config.examples.length > 0) {
        summary += `
  Example Endpoints: ${config.examples.length}`;
      }
    }

    summary += `

Next steps:
  1. Edit flapi.yaml to add your database connections
  2. Create endpoint YAML files in sqls/
  3. Write SQL templates in sqls/
  4. Run: flapii config validate --config ${path.join(displayDir === 'current directory' ? '.' : projectDir, 'flapi.yaml')}
  5. Start server: flapi -c ${path.join(displayDir === 'current directory' ? '.' : projectDir, 'flapi.yaml')}

Documentation:
  • Getting started: https://github.com/DataZooDE/flapi/blob/main/docs/guides/getting-started.md
  • REST endpoints:  https://github.com/DataZooDE/flapi/blob/main/docs/guides/rest-endpoints.md
  • Configuration:   https://github.com/DataZooDE/flapi/blob/main/docs/CONFIG_REFERENCE.md`;

    console.log(Console.box(summary, '✨ Project Setup Complete!'));
  }

  /**
   * Validate project YAML file
   */
  static async validateProjectConfig(
    projectDir: string,
    configPath: string
  ): Promise<{ valid: boolean; errors: string[] }> {
    try {
      const filePath = path.join(projectDir, configPath);

      // Check file exists
      await fs.access(filePath);

      const content = await fs.readFile(filePath, 'utf-8');
      const parsed = loadYaml(content);
      if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) {
        return {
          valid: false,
          errors: ['Invalid flapi.yaml: expected a YAML mapping'],
        };
      }
      const doc = parsed as Record<string, unknown>;
      const hasProjectName = typeof doc['project-name'] === 'string' && doc['project-name'].trim().length > 0;
      const hasConnections = doc['connections'] !== undefined && doc['connections'] !== null && typeof doc['connections'] === 'object';
      const hasTemplateSource = doc['template'] !== undefined && doc['template'] !== null && typeof doc['template'] === 'object';

      if (!hasProjectName || !hasConnections || !hasTemplateSource) {
        return {
          valid: false,
          errors: [
            !hasProjectName ? 'Missing required field: project-name' : '',
            !hasConnections ? 'Missing required field: connections' : '',
            !hasTemplateSource ? 'Missing required field: template (with a path)' : '',
          ].filter((e) => e),
        };
      }

      return { valid: true, errors: [] };
    } catch (error) {
      return {
        valid: false,
        errors: [
          `Validation error: ${error instanceof Error ? error.message : String(error)}`,
        ],
      };
    }
  }
}

/**
 * Helper to determine project directory
 */
export function resolveProjectDirectory(projectName?: string): string {
  if (!projectName || projectName === '.') {
    return '.';
  }
  return projectName;
}

/**
 * Helper to validate project name
 */
export function validateProjectName(name: string): { valid: boolean; error?: string } {
  if (!name || name.trim().length === 0) {
    return { valid: false, error: 'Project name cannot be empty' };
  }

  // Allow dots and hyphens, alphanumeric characters
  if (!/^[a-zA-Z0-9._-]+$/.test(name)) {
    return {
      valid: false,
      error: 'Project name must contain only letters, numbers, hyphens, underscores, or dots',
    };
  }

  // Check for special cases
  if (name === '.') {
    return { valid: true };
  }
  if (name === '..' || name.includes('..')) {
    return { valid: false, error: 'Project name cannot contain parent directory traversal (..)' };
  }

  // Check for invalid names
  if (name.includes(' ')) {
    return { valid: false, error: 'Project name cannot contain spaces' };
  }

  return { valid: true };
}
