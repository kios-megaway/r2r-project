# Security

[English](SECURITY.en.md) · [简体中文](SECURITY.md)

## Deployments

Replace example values with unique credentials for each cluster. Restrict file access and keep private keys, tokens and actual device network settings in `.local/` or outside this repository. Local APIs, diagnostics, monitoring and captures may expose device or application data. Configure [access controls](docs/en/developer-guide/system/security-and-grouping.md) and [API authentication](docs/en/reference/api.md); do not expose development ports to untrusted networks.

## Before committing

Run `python3 scripts/check_public_workspace.py`, repeat it with `--staged` after staging, and manually review the diff. If a credential is exposed, revoke or rotate it immediately, update deployment settings and remove affected records as appropriate.

## Reporting

Only post sanitized reproduction steps, versions and essential logs in public issues. For nonpublic vulnerabilities or credential exposures contact `kioswong@megawaytec.com` with subject `[R2R Security] <summary>`. Include affected versions, impact, a minimal reproduction and contact details. Redact attachments. Never post secrets, real device data or full captures in issues or pull requests. Agree on a secure channel before sending any sensitive material.
