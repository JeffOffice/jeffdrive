#!/bin/sh
# Starts a real S3-compatible server in docker on this computer, makes a
# bucket, runs the conformance program (drivebucket) against it, and removes
# the container and its data at the end, even when something fails.
#
# Usage: tools/bucket-test.sh <garage|minio> [drivebucket options]
#   Options go to drivebucket (--speed, --limit-check: see tests/drivebucket.cpp); with --speed the
#   server's in-memory disk is 12 GB instead of 3, and the data and the server stay in memory.
#   garage  dxflrs/garage (the Garage project's own image), container jd-test-garage
#   minio   container jd-test-minio from the image named in JD_MINIO_IMAGE. MinIO's
#           community edition no longer publishes images (docs/services.md says why), so there
#           is no default, and this branch has not been run yet.
# The server listens on 127.0.0.1 only, on an unusual port. The access key and
# secret are made fresh for each run, passed to the container through the
# environment, and never written into the repository or printed. Exit code 0:
# every check passed.
root=$(cd "$(dirname "$0")/.." && pwd)
svc=$1
shift
disk=3g
for a in "$@"; do [ "$a" = --speed ] && disk=12g; done
case "$svc" in
    garage) name=jd-test-garage; port=29190 ;;
    minio)  name=jd-test-minio;  port=29191 ;;
    *) echo "usage: tools/bucket-test.sh <garage|minio>"; exit 2 ;;
esac
work=$(mktemp -d "${TMPDIR:-/tmp}/jd-bucket-XXXXXX") || exit 2
chmod 700 "$work"
cleanup() {
    docker rm -f -v "$name" >/dev/null 2>&1
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 130' INT TERM
cap=""
if command -v systemd-run >/dev/null 2>&1; then cap="systemd-run --user --scope -q -p MemoryMax=16G"; fi
hex() { od -An -N"$1" -tx1 /dev/urandom | tr -d ' \n'; }

# 1. the conformance program, built once and kept
bin="$root/build/bucket-bin"
launcher=""
if command -v ccache >/dev/null 2>&1; then launcher="-DCMAKE_CXX_COMPILER_LAUNCHER=ccache"; fi
if ! cmake -S "$root" -B "$bin" -G Ninja -DCMAKE_BUILD_TYPE=Release $launcher >"$work/build.log" 2>&1 ||
   ! $cap ninja -C "$bin" -j8 drivebucket >>"$work/build.log" 2>&1; then
    tail -n 20 "$work/build.log"
    echo "bucket-test: BUILD FAILED"
    exit 1
fi

# 2. the server
docker rm -f -v "$name" >/dev/null 2>&1   # only a leftover of ours, by name
region=us-east-1
bucket=jd-test
case "$svc" in
garage)
    image=dxflrs/garage:v2.6.0
    region=garage
    cat >"$work/garage.toml" <<TOML
metadata_dir = "/var/lib/garage/meta"
data_dir = "/var/lib/garage/data"
db_engine = "sqlite"
replication_factor = 1
rpc_bind_addr = "127.0.0.1:3901"
rpc_public_addr = "127.0.0.1:3901"
[s3_api]
s3_region = "garage"
api_bind_addr = "[::]:3900"
[admin]
api_bind_addr = "127.0.0.1:3903"
TOML
    export GARAGE_RPC_SECRET=$(hex 32) GARAGE_ADMIN_TOKEN=$(hex 24) GARAGE_METRICS_TOKEN=$(hex 24)
    docker run -d --name "$name" -p 127.0.0.1:$port:3900 --tmpfs /var/lib/garage:rw,size=$disk \
        -v "$work/garage.toml:/etc/garage.toml:ro" \
        -e GARAGE_RPC_SECRET -e GARAGE_ADMIN_TOKEN -e GARAGE_METRICS_TOKEN "$image" >/dev/null || { echo "bucket-test: cannot start $image"; exit 1; }
    unset GARAGE_RPC_SECRET GARAGE_ADMIN_TOKEN GARAGE_METRICS_TOKEN
    g() { docker exec "$name" /garage "$@"; }
    i=0
    until g status >/dev/null 2>&1; do
        i=$((i + 1)); [ $i -gt 60 ] && { echo "bucket-test: garage did not start"; docker logs "$name" 2>&1 | tail -5; exit 1; }
        sleep 1
    done
    node=$(g node id -q 2>/dev/null | cut -d@ -f1)
    g layout assign -z dc1 -c 4G "$node" >/dev/null 2>&1 &&
    g layout apply --version 1 >/dev/null 2>&1 || { echo "bucket-test: garage layout failed"; exit 1; }
    g bucket create $bucket >/dev/null 2>&1 || { echo "bucket-test: cannot create the bucket"; exit 1; }
    g key create jd-test >"$work/key.txt" 2>&1 || { echo "bucket-test: cannot create the key"; exit 1; }
    access=$(sed -n 's/^Key ID: *//p' "$work/key.txt" | head -n 1)
    secret=$(sed -n 's/^Secret key: *//p' "$work/key.txt" | head -n 1)
    rm -f "$work/key.txt"
    g bucket allow --read --write --owner $bucket --key jd-test >/dev/null 2>&1 || { echo "bucket-test: cannot grant the key"; exit 1; }
    ;;
minio)
    image=$JD_MINIO_IMAGE
    if [ -z "$image" ] || ! docker image inspect "$image" >/dev/null 2>&1; then
        echo "bucket-test: no MinIO image. The community edition's official images are gone (docs/services.md);"
        echo "bucket-test: set JD_MINIO_IMAGE to a local image of an official MinIO build to run this."
        exit 3
    fi
    access=$(hex 8); secret=$(hex 16)
    export MINIO_ROOT_USER=$access MINIO_ROOT_PASSWORD=$secret
    docker run -d --name "$name" -p 127.0.0.1:$port:9000 --tmpfs /data:rw,size=$disk \
        -e MINIO_ROOT_USER -e MINIO_ROOT_PASSWORD "$image" server /data >/dev/null || { echo "bucket-test: cannot start $image"; exit 1; }
    unset MINIO_ROOT_USER MINIO_ROOT_PASSWORD
    ;;
esac

# 3. wait for the S3 port, make the bucket where the server did not, run the program
i=0
until curl -s -o /dev/null --max-time 2 "http://127.0.0.1:$port/"; do
    i=$((i + 1)); [ $i -gt 60 ] && { echo "bucket-test: $svc does not answer on 127.0.0.1:$port"; exit 1; }
    sleep 1
done
export JD_S3_ENDPOINT="http://127.0.0.1:$port" JD_S3_REGION=$region JD_S3_BUCKET=$bucket \
       JD_S3_ACCESS_KEY=$access JD_S3_SECRET_KEY=$secret JD_S3_TMP="$work/tmp"
mkdir -p "$work/tmp"
if [ "$svc" = minio ]; then
    # MinIO makes a bucket through the S3 call for it, which S3Store has no use for: curl signs one.
    # The keys go to curl in a private file, not on its command line.
    printf 'user = "%s:%s"\n' "$access" "$secret" >"$work/curlrc"
    curl -s -o /dev/null -f --max-time 20 -K "$work/curlrc" --aws-sigv4 "aws:amz:$region:s3" -X PUT \
        "http://127.0.0.1:$port/$bucket" || { echo "bucket-test: cannot create the bucket"; exit 1; }
    rm -f "$work/curlrc"
fi
start=$(date +%s)
$cap timeout -k 10 1500 "$bin/drivebucket" "$@"
code=$?
if [ $# -eq 0 ] && [ $code -eq 0 ]; then
    # the command-line front end of Test This Bucket, as it will be run against the hosted services
    JD_ACCESS_KEY_ID=$access JD_SECRET_ACCESS_KEY=$secret $cap timeout -k 10 120 "$bin/drivebucket" --test "$JD_S3_ENDPOINT" "$region" "$bucket"
    code=$?
    echo "bucket-test: drivebucket --test exit $code"
fi
echo "bucket-test: $svc exit $code in $(( $(date +%s) - start )) s"
exit $code
