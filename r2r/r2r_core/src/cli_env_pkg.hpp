/**
 * @file cli_env_pkg.hpp
 * @brief env Packable Reusable Core for Migration: Single Environment Export / Importing + sha256 Tool
 *
 * `r2r env export/import` (a package environment) and `r2r project export/import` (engineering components)
 * The same set of "-named environments → List of + offline wheels → Rebuild the venv" approach.
 * The core is drawn here, called in two places to avoid copying the requirements/wheels/sha256 logic.
 *
 * Why venv can't make a whole directory copy: pyvenv.cfg and pip created a bin/ script and shebang wrote to be created
 * The absolute path of the time interpreter. The switch to / is invalid. Therefore, only the requirements.txt + offline wheels/ is exported.
 * Importend rebuilds venv with target interpreter and exits pip.
 */

#pragma once

#include <filesystem>
#include <string>

namespace r2r::envpkg {

/// OpenSSL EVP Calculator file sha256, lowercase hex; failed to return empty string.
std::string sha256_file(const std::filesystem::path& p);

/// Validates the SHA256SUMS in a package directory. Returns an empty string of = to pass; the first non-empty = failure statement.
std::string verify_sha256sums(const std::filesystem::path& pkg_root);

/// venv decision: pyvenv.cfg exists.
bool venv_ready(const std::filesystem::path& env_root);

/// Export a single named environment to dest_dir (in situ fill, no tar, no package metadata/SHA256SUMS):
///   dest_dir/primitives/*.py → R2R_*.py under env_root/primitives
///   dest_dir/requirements.txt → pip freeze (filtration -e)
///   dest_dir/wheels/*.whl → pip download (offline reconstruction)
/// Returns: out_py_version fills the "Python X.Y.Z" of the venv. Successfully returns the true (wheels downloads more than warn).
bool export_env_into(const std::filesystem::path& dest_dir,
                     const std::filesystem::path& env_root,
                     std::string& out_py_version);

/// Recreate the named environment from src_dir (including primitives/ requirements.txt wheels/) in env_root:
/// Python_cmd constructs venv→ offline pip install. Python_cmd is empty and guesss by py_version.
/// Returns site-packages absolute path (out_site), and returns true successfully.
bool import_env_from(const std::filesystem::path& src_dir,
                     const std::filesystem::path& env_root,
                     const std::string& py_version,
                     const std::string& python_cmd,
                     std::string& out_site);

}  // namespace r2r::envpkg
