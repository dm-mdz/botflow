/**
 ******************************************************************************
 * @file    bf_api_mcp_schemas_sec.inc
 * @brief   BF-750 / BF-683 / BF-701 安全、密码箱、终端与跨机执行 MCP 工具严格
 *          JSON Schema 定义（供 bf_api_mcp_registry.c 唯一包含，清零 NULL Schema）。
 ******************************************************************************
 */

static const char BF_MCP_SCHEMA_SEC_VAULT_LIST[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"scope\":{\"type\":\"string\",\"maxLength\":128,"
    "\"description\":\"Optional exact scope filter; returns non-sensitive metadata only (0 "
    "plaintext)\"}}}";

static const char BF_MCP_SCHEMA_SEC_VAULT_REQUEST_ACCESS[] =
    "{\"type\":\"object\",\"required\":[\"ref_id\"],\"properties\":{"
    "\"ref_id\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":64,"
    "\"description\":\"Existing vault ref_id to pre-request 30-minute access lease (0 plaintext)\"},"
    "\"usage_kind\":{\"type\":\"string\","
    "\"enum\":[\"*\",\"vault_run\",\"term_secret\",\"browser_autofill\"],"
    "\"description\":\"Target usage kind (default * covering all vault operations)\"},"
    "\"scope_pattern\":{\"type\":\"string\",\"maxLength\":256,"
    "\"description\":\"Optional origin or executable scope pattern (default *)\"},"
    "\"reason\":{\"type\":\"string\",\"maxLength\":256},"
    "\"conv_id\":{\"type\":\"integer\"}}}";

static const char BF_MCP_SCHEMA_SEC_REQUEST_CREDENTIAL[] =
    "{\"type\":\"object\",\"required\":[\"scope\"],\"properties\":{"
    "\"scope\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":128,"
    "\"description\":\"Target domain or credential scope (required)\"},"
    "\"username\":{\"type\":\"string\",\"maxLength\":128},"
    "\"note\":{\"type\":\"string\",\"maxLength\":256},"
    "\"reason\":{\"type\":\"string\",\"maxLength\":256},"
    "\"title\":{\"type\":\"string\",\"maxLength\":192},"
    "\"conv_id\":{\"type\":\"integer\"},"
    "\"turn_id\":{\"type\":\"integer\"}}}";

static const char BF_MCP_SCHEMA_SEC_VAULT_RUN[] =
    "{\"type\":\"object\",\"required\":[\"exe\"],\"properties\":{"
    "\"ref_id\":{\"type\":\"string\",\"maxLength\":64,"
    "\"description\":\"Default vault ref_id for injections\"},"
    "\"injections\":{\"type\":\"array\",\"maxItems\":16,"
    "\"description\":\"Secrets injected into child process via @file(:0600) or @env\","
    "\"items\":{\"type\":\"object\",\"required\":[\"env\"],\"properties\":{"
    "\"env\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":63},"
    "\"ref_id\":{\"type\":\"string\",\"maxLength\":64},"
    "\"mode\":{\"type\":\"string\",\"enum\":[\"env\",\"file\",\"@env\",\"@file\","
    "\"@file:0600\"]}}}},"
    "\"exe\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":512,"
    "\"description\":\"Executable path or name (no shell; reflective commands blocked)\"},"
    "\"args\":{\"type\":\"array\",\"maxItems\":64,\"items\":{\"type\":\"string\"}},"
    "\"cwd\":{\"type\":\"string\",\"maxLength\":512},"
    "\"timeout_ms\":{\"type\":\"integer\",\"minimum\":100,\"maximum\":300000},"
    "\"conv_id\":{\"type\":\"integer\"}}}";

static const char BF_MCP_SCHEMA_TOOL_TERM_OPEN[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"program\":{\"type\":\"string\",\"maxLength\":256,"
    "\"description\":\"Program to launch (default @shell)\"},"
    "\"cwd\":{\"type\":\"string\",\"maxLength\":512},"
    "\"cols\":{\"type\":\"integer\",\"minimum\":20,\"maximum\":500},"
    "\"rows\":{\"type\":\"integer\",\"minimum\":5,\"maximum\":200},"
    "\"pty\":{\"type\":\"boolean\",\"description\":\"Use interactive PTY (default true)\"}}}";

static const char BF_MCP_SCHEMA_TOOL_TERM_WRITE[] =
    "{\"type\":\"object\",\"required\":[\"term_id\",\"data\"],\"properties\":{"
    "\"term_id\":{\"type\":\"integer\",\"minimum\":1},"
    "\"data\":{\"type\":\"string\",\"maxLength\":65536}}}";

static const char BF_MCP_SCHEMA_TOOL_TERM_WRITE_SECRET[] =
    "{\"type\":\"object\",\"required\":[\"term_id\",\"ref_id\"],\"properties\":{"
    "\"term_id\":{\"type\":\"integer\",\"minimum\":1},"
    "\"ref_id\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":64,"
    "\"description\":\"Vault ref_id written directly to PTY without exposing plaintext\"},"
    "\"vault_ref_id\":{\"type\":\"string\",\"maxLength\":64},"
    "\"append_newline\":{\"type\":\"boolean\",\"description\":\"Append trailing newline (default "
    "true)\"},"
    "\"conv_id\":{\"type\":\"integer\"}}}";

static const char BF_MCP_SCHEMA_TOOL_TERM_READ[] =
    "{\"type\":\"object\",\"required\":[\"term_id\"],\"properties\":{"
    "\"term_id\":{\"type\":\"integer\",\"minimum\":1},"
    "\"since_offset\":{\"type\":\"integer\",\"minimum\":0}}}";

/* BF_MCP_SCHEMA_BROWSER_AUTOFILL is provided by bf_api_mcp_schemas_browser.inc (Train 2-0A). */

static const char BF_MCP_SCHEMA_TOOL_EXEC[] =
    "{\"type\":\"object\",\"required\":[\"target_device_id\",\"op\"],\"properties\":{"
    "\"target_device_id\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":63,"
    "\"description\":\"Managed target device_id authorized via 6428/6429\"},"
    "\"op\":{\"type\":\"string\",\"enum\":[\"file.read\",\"file.write\",\"cmd.run\",\"git.op\","
    "\"cua.action\"]},"
    "\"target_path\":{\"type\":\"string\",\"maxLength\":1024},"
    "\"cmd\":{\"type\":\"string\",\"maxLength\":512},"
    "\"args\":{\"type\":\"array\",\"maxItems\":64,\"items\":{\"type\":\"string\"}},"
    "\"cwd\":{\"type\":\"string\",\"maxLength\":512},"
    "\"timeout_ms\":{\"type\":\"integer\",\"minimum\":100,\"maximum\":300000},"
    "\"env_allowlist\":{\"type\":\"array\",\"maxItems\":32,\"items\":{\"type\":\"string\"}},"
    "\"bot_id\":{\"type\":\"integer\"},"
    "\"proj_id\":{\"type\":\"integer\"},"
    "\"proj_uid\":{\"type\":\"string\",\"maxLength\":64},"
    "\"origin_device_id\":{\"type\":\"string\",\"maxLength\":64},"
    "\"cluster_epoch\":{\"type\":\"integer\"},"
    "\"bind_epoch\":{\"type\":\"integer\"},"
    "\"payload_sha256\":{\"type\":\"string\",\"maxLength\":64},"
    "\"nonce\":{\"type\":\"string\",\"maxLength\":64},"
    "\"sig_hex\":{\"type\":\"string\",\"maxLength\":128}}}";

static const char BF_MCP_SCHEMA_BOT_SET_MANAGED_DEVICES[] =
    "{\"type\":\"object\",\"required\":[\"bot_id\"],\"properties\":{"
    "\"bot_id\":{\"type\":\"integer\",\"minimum\":1,"
    "\"description\":\"Target same-project bot ID\"},"
    "\"bot_uid\":{\"type\":\"string\",\"maxLength\":64,"
    "\"description\":\"Optional stable target bot UID for follower forwarding\"},"
    "\"device_ids\":{\"type\":\"array\",\"maxItems\":32,"
    "\"items\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":63},"
    "\"description\":\"Declarative desktop cluster device_id allowlist (empty array revokes "
    "all managed devices; tier=1 phone/tablet rejected)\"},"
    "\"grant_all\":{\"type\":\"boolean\","
    "\"description\":\"When true, grants all desktop cluster nodes (role_tier>=10); when false, "
    "revokes all managed devices\"},"
    "\"scope_mask\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":7,"
    "\"description\":\"Optional scope bitmask for device_ids/grant_all (1=read, 2=write/cmd, "
    "4=desktop/browser, default 7)\"},"
    "\"items\":{\"type\":\"array\",\"maxItems\":32,"
    "\"description\":\"Backward-compatible per-device items [{target_device_id, enabled?, "
    "scope_mask?}]\","
    "\"items\":{\"type\":\"object\",\"required\":[\"target_device_id\"],\"properties\":{"
    "\"target_device_id\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":63},"
    "\"enabled\":{\"type\":\"boolean\"},"
    "\"scope_mask\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":7}}}}}}";
