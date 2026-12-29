#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate checksums, SPDX SBOM, and provenance for release artifacts."""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import pathlib
import re
import uuid


def sha256(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def sdk_version(root: pathlib.Path) -> str:
    text = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    match = re.search(r"project\s*\(\s*orpheus\s+VERSION\s+(\d+\.\d+\.\d+)", text, re.I)
    if match is None:
        raise RuntimeError("CMake project version not found")
    return match.group(1)


VENDORED_DR_LIBS = ("dr_wav.h", "dr_flac.h", "dr_mp3.h")


def vendored_packages(root: pathlib.Path) -> list[dict]:
    """SPDX packages for the vendored sources compiled into the libraries."""
    directory = root / "third_party" / "dr_libs"
    readme = (directory / "README.md").read_text(encoding="utf-8")
    match = re.search(r"Pin: master commit `([0-9a-f]{40})`", readme)
    if match is None:
        raise RuntimeError("dr_libs pin not found in third_party/dr_libs/README.md")
    commit = match.group(1)
    packages = []
    for header in VENDORED_DR_LIBS:
        name = header.removesuffix(".h")
        packages.append(
            {
                "SPDXID": f"SPDXRef-Package-{name.replace('_', '-')}",
                "name": name,
                "versionInfo": commit,
                "downloadLocation": f"git+https://github.com/mackron/dr_libs@{commit}",
                "filesAnalyzed": False,
                "checksums": [{"algorithm": "SHA256", "checksumValue": sha256(directory / header)}],
                "licenseConcluded": "MIT-0",
                "licenseDeclared": "Unlicense OR MIT-0",
                "copyrightText": "Copyright 2023 David Reid",
            }
        )
    return packages


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=pathlib.Path, required=True)
    parser.add_argument("--output", type=pathlib.Path, required=True)
    parser.add_argument("artifacts", nargs="+", type=pathlib.Path)
    args = parser.parse_args()

    root = args.root.resolve()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    artifacts = sorted((path.resolve() for path in args.artifacts), key=lambda path: path.name)
    for artifact in artifacts:
        if not artifact.is_file():
            raise FileNotFoundError(artifact)

    version = sdk_version(root)
    checksums = {artifact.name: sha256(artifact) for artifact in artifacts}
    checksum_text = "".join(f"{digest}  {name}\n" for name, digest in checksums.items())
    (output / "SHA256SUMS").write_text(checksum_text, encoding="utf-8")

    created = dt.datetime.now(dt.timezone.utc).replace(microsecond=0).isoformat().replace("+00:00", "Z")
    namespace_seed = f"treefall-sdk:{version}:{os.environ.get('GITHUB_SHA', 'local')}"
    namespace = f"https://treefall-sdk.invalid/spdx/{uuid.uuid5(uuid.NAMESPACE_URL, namespace_seed)}"
    files = []
    relationships = []
    for index, artifact in enumerate(artifacts, start=1):
        spdx_id = f"SPDXRef-Artifact-{index}"
        files.append(
            {
                "SPDXID": spdx_id,
                "fileName": artifact.name,
                "checksums": [{"algorithm": "SHA256", "checksumValue": checksums[artifact.name]}],
            }
        )
        relationships.append(
            {
                "spdxElementId": "SPDXRef-Package-TreefallSDK",
                "relationshipType": "CONTAINS",
                "relatedSpdxElement": spdx_id,
            }
        )

    vendored = vendored_packages(root)
    for package in vendored:
        relationships.append(
            {
                "spdxElementId": "SPDXRef-Package-TreefallSDK",
                "relationshipType": "CONTAINS",
                "relatedSpdxElement": package["SPDXID"],
            }
        )

    sbom = {
        "spdxVersion": "SPDX-2.3",
        "dataLicense": "CC0-1.0",
        "SPDXID": "SPDXRef-DOCUMENT",
        "name": f"treefall-sdk-{version}",
        "documentNamespace": namespace,
        "creationInfo": {"created": created, "creators": ["Tool: generate_release_evidence.py"]},
        "packages": [
            {
                "SPDXID": "SPDXRef-Package-TreefallSDK",
                "name": "treefall-sdk",
                "versionInfo": version,
                "downloadLocation": "NOASSERTION",
                "filesAnalyzed": True,
                "licenseConcluded": "MIT",
                "licenseDeclared": "MIT",
                "externalRefs": [],
            }
        ]
        + vendored,
        "files": files,
        "relationships": relationships,
    }
    (output / "treefall-sdk.spdx.json").write_text(
        json.dumps(sbom, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )

    provenance = {
        "_type": "https://in-toto.io/Statement/v1",
        "subject": [
            {"name": name, "digest": {"sha256": digest}} for name, digest in checksums.items()
        ],
        "predicateType": "https://slsa.dev/provenance/v1",
        "predicate": {
            "buildDefinition": {
                "buildType": "https://cmake.org/cpack/zip/v1",
                "externalParameters": {"sdkVersion": version},
                "internalParameters": {},
                "resolvedDependencies": [
                    {
                        "uri": f"git+https://github.com/{os.environ.get('GITHUB_REPOSITORY', 'boot-industries/treefall-sdk')}@{os.environ.get('GITHUB_SHA', 'local')}"
                    }
                ],
            },
            "runDetails": {
                "builder": {
                    "id": "https://github.com/actions/runner"
                    if os.environ.get("GITHUB_ACTIONS") == "true"
                    else "urn:treefall-sdk:local-build"
                },
                "metadata": {
                    "invocationId": os.environ.get("GITHUB_RUN_ID", "local"),
                    "startedOn": created,
                },
            },
        },
    }
    (output / "treefall-sdk.provenance.json").write_text(
        json.dumps(provenance, indent=2, sort_keys=True) + "\n", encoding="utf-8"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
