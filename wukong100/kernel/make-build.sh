#!/bin/bash

# Copyright (C) 2023 HiHope Open Source Organization.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

set -e
set -x
# ${1} is root_build_dir from BUILD.gn
echo root_build_dir give us '${1}'
KERNEL_PATH=${1}/kernel/src_tmp/linux-6.6
# Use the current packing script even when the kernel itself was not rebuilt.
script_dir=$(cd "$(dirname "$0")" && pwd)

cp -f ${1}/packages/phone/images/${2}.img ${KERNEL_PATH}/mkboot/dist/
cd ${KERNEL_PATH}

"${script_dir}/make_boot.sh" "${2}"
