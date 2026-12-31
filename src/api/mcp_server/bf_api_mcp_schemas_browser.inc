/**
 ******************************************************************************
 * @file    bf_api_mcp_schemas_browser.inc
 * @brief   BF-756 / BF-762: JSON Schemas for built-in browser MCP tools
 *          (botflow_browser_cdp, botflow_browser_act, botflow_browser_takeover,
 *          botflow_browser_autofill).
 ******************************************************************************
 */

#define BF_MCP_SCHEMA_BROWSER_CDP                                                                  \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"method\":{\"type\":\"string\",\"description\":"                                               \
  "\"Allowlisted CDP method (e.g. Page.navigate, Page.captureScreenshot, DOM.getOuterHTML, "       \
  "Runtime.evaluate, Input.dispatchMouseEvent, Input.dispatchKeyEvent, Input.insertText)\"},"      \
  "\"params\":{\"type\":\"object\",\"description\":"                                               \
  "\"Optional CDP method parameters object\"},"                                                    \
  "\"url\":{\"type\":\"string\",\"description\":"                                                  \
  "\"Optional target URL for ACL pre-check (auto-extracted from params.url on Page.navigate)\"},"  \
  "\"peer_id\":{\"type\":\"string\",\"description\":"                                              \
  "\"Optional authorized remote desktop peer device_id to relay CDP execution\"},"                 \
  "\"tab_id\":{\"type\":\"string\",\"description\":"                                               \
  "\"Optional browser tab identifier within the project session\"},"                               \
  "\"timeout_ms\":{\"type\":\"integer\",\"minimum\":20,\"maximum\":30000,\"description\":"         \
  "\"Optional bridge timeout in milliseconds (default 5000)\"}"                                    \
  "},\"required\":[\"method\"]}"

#define BF_MCP_SCHEMA_BROWSER_ACT                                                                  \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"action\":{\"type\":\"string\",\"enum\":[\"navigate\",\"snapshot\",\"click\",\"fill\","        \
  "\"select\",\"wait\",\"screenshot\",\"tabs\",\"eval_ro\"],\"description\":"                      \
  "\"High-level browser action verb (plaintext password fill is blocked; use "                     \
  "botflow_browser_autofill)\"},"                                                                  \
  "\"url\":{\"type\":\"string\",\"description\":\"Target URL (required for navigate)\"},"          \
  "\"ref\":{\"type\":\"string\",\"description\":\"Element accessibility ref from snapshot\"},"     \
  "\"selector\":{\"type\":\"string\",\"description\":\"CSS selector for target element\"},"        \
  "\"value\":{\"type\":\"string\",\"description\":\"Non-secret input value for fill/select\"},"    \
  "\"text\":{\"type\":\"string\",\"description\":\"Optional text for fill/wait\"},"                \
  "\"expression\":{\"type\":\"string\",\"description\":\"Read-only JS expression for eval_ro\"},"  \
  "\"op\":{\"type\":\"string\",\"description\":\"Tab operation (list/new/switch/close)\"},"        \
  "\"peer_id\":{\"type\":\"string\",\"description\":"                                              \
  "\"Optional authorized remote desktop peer device_id\"},"                                        \
  "\"tab_id\":{\"type\":\"string\",\"description\":\"Optional browser tab identifier\"},"          \
  "\"params\":{\"type\":\"object\",\"description\":\"Optional extra action parameters\"},"         \
  "\"timeout_ms\":{\"type\":\"integer\",\"minimum\":20,\"maximum\":30000,\"description\":"         \
  "\"Optional bridge timeout in milliseconds (default 5000)\"}"                                    \
  "},\"required\":[\"action\"]}"

#define BF_MCP_SCHEMA_BROWSER_TAKEOVER                                                             \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"title\":{\"type\":\"string\",\"description\":"                                                \
  "\"Human-readable takeover request title (e.g. CAPTCHA or login verification)\"},"               \
  "\"origin\":{\"type\":\"string\",\"description\":\"Page origin requesting human takeover\"},"    \
  "\"conv_id\":{\"type\":\"integer\",\"description\":\"Optional conversation ID\"},"               \
  "\"reason\":{\"type\":\"string\",\"description\":\"Optional context explaining why takeover is " \
  "needed\"}"                                                                                      \
  "}}"

#define BF_MCP_SCHEMA_BROWSER_AUTOFILL                                                             \
  "{\"type\":\"object\",\"properties\":{"                                                          \
  "\"ref_id\":{\"type\":\"string\",\"description\":\"Vault credential reference ID\"},"            \
  "\"expected_origin\":{\"type\":\"string\",\"description\":"                                      \
  "\"Strict expected page origin (scheme://host[:port]) verified before fill\"},"                  \
  "\"target_url\":{\"type\":\"string\",\"description\":\"Optional full target URL\"},"             \
  "\"selector\":{\"type\":\"string\",\"description\":"                                             \
  "\"Optional CSS selector (defaults to input[type=password])\"},"                                 \
  "\"timeout_ms\":{\"type\":\"integer\",\"minimum\":20,\"maximum\":30000,\"description\":"         \
  "\"Optional bridge timeout in milliseconds (default 5000)\"}"                                    \
  "},\"required\":[\"ref_id\",\"expected_origin\"]}"
