#!/bin/sh
# Transfer staged artifacts to the Central Publisher Portal.
# The OSSRH staging API differentiates uploads by IP, so this must run
# on the same runner/IP immediately after the Gradle publish step.
# publishing_type=automatic releases after Portal validation passes.
set -eu
: "${MAVEN_CENTRAL_USERNAME:?Missing MAVEN_CENTRAL_USERNAME}"
: "${MAVEN_CENTRAL_PASSWORD:?Missing MAVEN_CENTRAL_PASSWORD}"
namespace="${1:-com.weenas}"
auth=$(printf '%s:%s' "$MAVEN_CENTRAL_USERNAME" "$MAVEN_CENTRAL_PASSWORD" | base64 | tr -d '\n')
curl --fail-with-body --show-error --silent \
  -X POST \
  -H "Authorization: Bearer $auth" \
  "https://ossrh-staging-api.central.sonatype.com/manual/upload/defaultRepository/${namespace}?publishing_type=automatic"
echo
echo "Central Portal deployment created for ${namespace} (publishing_type=automatic)"
