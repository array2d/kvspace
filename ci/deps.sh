#!/usr/bin/env bash
set -euo pipefail
project=$(cd "$(dirname "$0")/.." && pwd)
destination="$project/build/dependencies"
mkdir -p "$destination"
source_directory=$(mktemp -d)
trap 'rm -rf -- "$source_directory"' EXIT

fetch_headers() {
    local repository=$1 revision=$2
    local checkout="$source_directory/$repository"
    git init -q "$checkout"
    git -C "$checkout" fetch -q --depth 1 "https://github.com/array2d/$repository.git" "$revision"
    git -C "$checkout" archive FETCH_HEAD include | tar -xf - -C "$destination"
    printf '%s %s\n' "$repository" "$(git -C "$checkout" rev-parse 'FETCH_HEAD^{commit}')"
}

fetch_headers blockmalloc v0.2.1
fetch_headers nestedslotboxmalloc v0.2.1
