#!/usr/bin/env bash
# Install the ROS 2 APT source package at an explicitly pinned version.
#
# setup-ros 0.7.19 resolves the ros-apt-source version by calling the GitHub
# REST API and parsing "tag_name" out of the response. A rate-limited response
# is not JSON, so the version comes out empty, the download URL ends up with an
# empty path segment, and CI dies in about 30 seconds on a 404 that has nothing
# to do with the code under test.
#
# Installing the pinned package first leaves the ROS repository already
# configured, which is the condition setup-ros checks before it resolves a
# version, so the lookup never runs. It also makes the version explicit instead
# of "whatever is latest".
set -euo pipefail

version="${1:-1.3.0}"
ubuntu_codename=$(
  . /etc/os-release
  printf '%s' "${UBUNTU_CODENAME:-${VERSION_CODENAME}}"
)
package="ros2-apt-source_${version}.${ubuntu_codename}_all.deb"
url="https://github.com/ros-infrastructure/ros-apt-source/releases/download/${version}/${package}"

printf 'Installing %s\n' "$url"
curl --fail --silent --show-error --location --retry 5 --retry-delay 2 \
  -o "/tmp/${package}" "$url"
sudo dpkg -i "/tmp/${package}"
rm -f "/tmp/${package}"
sudo apt-get update
