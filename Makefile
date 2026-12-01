# Copyright ScyllaDB, Inc.
#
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

MAKEFILE_PATH := $(abspath $(dir $(abspath $(lastword $(MAKEFILE_LIST)))))

CMAKE ?= cmake
CTEST ?= ctest
HAWKEYE ?= hawkeye

BUILD_DIR ?= build
CHECK_BUILD_DIR ?= build-check
CHECK_CXX_FLAGS ?= -Wall -Wextra -Werror
BUILD_CMAKE_FLAGS ?= -DALTERNATOR_CLIENT_CPP_REQUIRE_AWS=OFF
INTEGRATION_CMAKE_FLAGS ?= -DALTERNATOR_CLIENT_CPP_ENABLE_AWS=ON -DALTERNATOR_CLIENT_CPP_REQUIRE_AWS=ON

COMPOSE := docker compose -f $(MAKEFILE_PATH)/test/docker-compose.yml

.PHONY: build
build:
	$(CMAKE) -S . -B $(BUILD_DIR) $(BUILD_CMAKE_FLAGS)
	$(CMAKE) --build $(BUILD_DIR) --parallel

.PHONY: check
check: check-license-headers
	$(CMAKE) -S . -B $(CHECK_BUILD_DIR) -DCMAKE_CXX_FLAGS="$(CHECK_CXX_FLAGS)" -DALTERNATOR_CLIENT_CPP_ENABLE_AWS=OFF
	$(CMAKE) --build $(CHECK_BUILD_DIR) --parallel

.PHONY: check-license-headers
check-license-headers:
	$(HAWKEYE) check

.PHONY: test
test: build check test-unit test-integration

.PHONY: test-unit
test-unit:
	$(CMAKE) -S . -B $(BUILD_DIR) $(BUILD_CMAKE_FLAGS)
	$(CMAKE) --build $(BUILD_DIR) --parallel
	$(CTEST) --test-dir $(BUILD_DIR) --output-on-failure -E Integration

.PHONY: build-integration
build-integration:
	$(CMAKE) -S . -B $(BUILD_DIR) $(INTEGRATION_CMAKE_FLAGS)
	$(CMAKE) --build $(BUILD_DIR) --parallel
	$(CTEST) --test-dir $(BUILD_DIR) --output-on-failure -R "alternator_client_cpp_aws_.*tests_present"

.PHONY: test-integration
test-integration: build-integration scylla-start
	ALTERNATOR_CLIENT_CPP_RUN_INTEGRATION=1 \
	ALTERNATOR_CLIENT_CPP_CA_FILE=$(MAKEFILE_PATH)/test/scylla/db.crt \
	$(CTEST) --test-dir $(BUILD_DIR) --output-on-failure -R Integration

.PHONY: .prepare-cert
.prepare-cert:
	@[ -f "$(MAKEFILE_PATH)/test/scylla/db.key" ] || (echo "Prepare certificate" && cd "$(MAKEFILE_PATH)/test/scylla" && openssl req -subj "/C=US/ST=Denial/L=Springfield/O=Dis/CN=www.example.com" -addext "subjectAltName=IP:172.41.0.2,IP:172.41.0.3,IP:172.41.0.4" -x509 -newkey rsa:4096 -keyout db.key -out db.crt -days 3650 -nodes && chmod 644 db.key)

.PHONY: scylla-start
scylla-start: .prepare-cert
	@sudo sysctl -w fs.aio-max-nr=10485760
	$(COMPOSE) up -d --wait

.PHONY: scylla-stop
scylla-stop:
	$(COMPOSE) down

.PHONY: scylla-kill
scylla-kill:
	$(COMPOSE) kill

.PHONY: scylla-rm
scylla-rm:
	$(COMPOSE) rm -f

.PHONY: clean
clean:
	$(CMAKE) -E rm -rf $(BUILD_DIR) $(CHECK_BUILD_DIR)

.PHONY: test-release-signing
test-release-signing:
	PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s scripts/release -p 'test_*.py' -v

.PHONY: test-release-notes
test-release-notes:
	npm ci --ignore-scripts --prefix .github
	node --test .github/tests/*.test.cjs
