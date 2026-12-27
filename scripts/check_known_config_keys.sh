#!/usr/bin/env bash
# Fails when src/config_manager.cpp reads a top-level key (config["x"]) that is
# missing from ConfigManager::KnownTopLevelKeys(), so the "unknown key" warning
# (#160) cannot drift and cry wolf.
set -euo pipefail
cd "$(dirname "$0")/.."
src=src/config_manager.cpp
table=$(sed -n '/KnownTopLevelKeys() {/,/return keys;/p' "$src")
# Endpoint-file keys also read from a node named `config` in this file.
endpoint_keys=" cache connection rate-limit request "
missing=0
for key in $(grep -o 'config\["[A-Za-z_-]*"\]' "$src" | sed 's/config\["//; s/"\]//' | sort -u); do
    [[ "$endpoint_keys" == *" $key "* ]] && continue
    if ! grep -q "\"$key\"" <<<"$table"; then
        echo "config key '$key' is read in $src but not in KnownTopLevelKeys()" >&2
        missing=1
    fi
done

# Endpoint files (#B4): every top-level key the endpoint parser reads must be in
# EndpointConfigParser::KnownTopLevelKeys(), and every key read inside an
# mcp-tool / mcp-resource / mcp-prompt block in KnownBlockKeys(); otherwise
# template.strict-endpoint-keys would refuse a key flAPI actually reads.
parser=src/endpoint_config_parser.cpp
ep_table=$(sed -n '/EndpointConfigParser::KnownTopLevelKeys() {/,/return keys;/p' "$parser")
ep_reads=$( { grep -o 'yaml_node\["[A-Za-z_-]*"\]' "$parser" | sed 's/yaml_node\["//; s/"\]//'
              grep -o 'safeGet<[^>]*>(yaml_node, "[A-Za-z_-]*"' "$parser" | sed 's/.*(yaml_node, "//; s/"$//'
              grep -o 'endpoint_config\["[A-Za-z_-]*"\]' "$src" | sed 's/endpoint_config\["//; s/"\]//'
            } | sort -u)
for key in $ep_reads; do
    if ! grep -q "\"$key\"" <<<"$ep_table"; then
        echo "endpoint key '$key' is read but not in EndpointConfigParser::KnownTopLevelKeys()" >&2
        missing=1
    fi
done
block_table=$(sed -n '/EndpointConfigParser::KnownBlockKeys() {/,/return blocks;/p' "$parser")
for pair in mcp_tool_node:mcp-tool mcp_resource_node:mcp-resource mcp_prompt_node:mcp-prompt; do
    var=${pair%%:*}; block=${pair#*:}
    row=$(sed -n "/{\"$block\"/,/}}/p" <<<"$block_table")
    for key in $( { grep -o "$var\[\"[A-Za-z_-]*\"\]" "$parser" | sed "s/$var\[\"//; s/\"\]//"
                    grep -o "safeGet<[^>]*>($var, \"[A-Za-z_-]*\"" "$parser" | sed "s/.*($var, \"//; s/\"$//"
                  } | sort -u); do
        if ! grep -q "\"$key\"" <<<"$row"; then
            echo "$block key '$key' is read but not in EndpointConfigParser::KnownBlockKeys()" >&2
            missing=1
        fi
    done
done
# Nested blocks, read through local variables inside one parse function each.
# function:variable:block
for spec in parseMcpToolFields:response_node:mcp-tool.response \
            parseMcpToolFields:tracing_node:mcp-tool.tracing \
            parseMcpToolFields:rl:mcp-tool.rate-limit \
            parseMcpResourceFields:response_node:mcp-resource.response; do
    fn=${spec%%:*}; rest=${spec#*:}; var=${rest%%:*}; block=${rest#*:}
    body=$(sed -n "/^void EndpointConfigParser::$fn(/,/^}/p" "$parser")
    row=$(sed -n "/{\"$block\"/,/}}/p" <<<"$block_table" | head -2)
    keys=$( { grep -o "$var\[\"[A-Za-z_-]*\"\]" <<<"$body" | sed "s/$var\[\"//; s/\"\]//"
              grep -o "safeGet<[^>]*>($var, \"[A-Za-z_-]*\"" <<<"$body" | sed "s/.*($var, \"//; s/\"$//"
            } | sort -u || true)
    if [[ -z "$keys" ]]; then
        echo "found no reads of '$var' in $fn; update the $block entry of this check" >&2
        missing=1
    fi
    for key in $keys; do
        if ! grep -q "\"$key\"" <<<"$row"; then
            echo "$block key '$key' is read but not in EndpointConfigParser::KnownBlockKeys()" >&2
            missing=1
        fi
    done
done
# Blocks read by ConfigManager and parseOperation, with the old spellings that are still accepted.
# file:function:variable:block
for spec in $src:ConfigManager::parseEndpointCache:cache_node:cache \
            $src:ConfigManager::parseEndpointCache:cursor_node:cache.cursor \
            $src:ConfigManager::parseEndpointCache:retention_node:cache.retention \
            $src:ConfigManager::parseEndpointHeartbeat:heartbeat_node:heartbeat \
            $parser:EndpointConfigParser::parseOperationConfig:operation_node:operation; do
    file=${spec%%:*}; rest=${spec#*:}; block=${rest##*:}; rest=${rest%:*}; var=${rest##*:}; fn=${rest%:*}
    body=$(sed -n "/^void $fn(/,/^}/p" "$file")
    row=$(sed -n "/{\"$block\"/,/}}/p" <<<"$block_table")
    old=$(sed -n '/OldSpellings(const std::string& block) {/,/^}/p' "$parser")
    keys=$( { grep -o "$var\[\"[A-Za-z_-]*\"\]" <<<"$body" | sed "s/$var\[\"//; s/\"\]//"
              grep -o "safeGet<[^(]*>($var, \"[A-Za-z_-]*\"" <<<"$body" | sed "s/.*($var, \"//; s/\"$//"
            } | sort -u || true)
    if [[ -z "$keys" ]]; then
        echo "found no reads of '$var' in $fn; update the $block entry of this check" >&2
        missing=1
    fi
    for key in $keys; do
        if ! grep -q "\"$key\"" <<<"$row$old"; then
            echo "$block key '$key' is read but not in EndpointConfigParser::KnownBlockKeys()" >&2
            missing=1
        fi
    done
done
exit $missing
