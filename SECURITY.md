# Security policy

## Reporting a vulnerability

Report it privately through GitHub:
[Security > Report a vulnerability](https://github.com/toyota-connected/ivi-homescreen/security/advisories/new).
Don't open a public issue or discuss it on Discord until a fix is out.

Include the version or commit, the backend and build options, and the steps or
input that trigger it.

## Scope

In scope is code in this repository, in particular the parts that take input
from outside the process:

- the MCP server ([security model](docs/mcp-security.md))
- platform channel and plugin message decoding
- `config.toml` and command-line parsing
- dma-buf, Wayland and DRM inputs from other processes

The Flutter engine, Mesa, GPU drivers, the compositor and third-party plugins
belong to their own projects; report problems there.

## Supported versions

Fixes land on `v3.0`.  Older branches don't get security updates.
