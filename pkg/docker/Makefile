#!/usr/bin/make

include ../../version
include ../shasum.mak

DEFAULT_VERSION := $(NXT_VERSION)

VERSION ?= $(DEFAULT_VERSION)
PATCHLEVEL ?= 1
RUST_VERSION ?= $(shell sed -n 's/^channel = "\(.*\)"$$/\1/p' ../../rust-toolchain.toml)

# Runtime versions are sourced from pkg/eol.json (single source of truth, same
# list release-docker.yml and build-local.sh build). Each VERSIONS_<module> and
# MODULES_SLIM below default to a jq read of it; override per module on the CLI,
# e.g. `make VERSIONS_go="1.25" dockerfiles`. The per-module build recipes
# (CONTAINER/CONFIGURE/INSTALL/RUN) stay here — they are logic, not versions.
EOL_JSON := ../eol.json
eol_versions = $(shell jq -r '.runtimes["$(1)"][].version' $(EOL_JSON) | tr '\n' ' ')

MODULES ?= go java node perl php python ruby wasm
MODULES_SLIM ?= $(shell jq -r '.runtimes | to_entries[] | select(any(.value[]; .slim==true)) | .key' $(EOL_JSON) | tr '\n' ' ')

VARIANT ?= trixie

VERSIONS_minimal ?=
CONTAINER_minimal ?= debian:$(VARIANT)-slim
CONFIGURE_minimal ?=
INSTALL_minimal ?=	version
RUN_minimal ?=		/bin/true
MODULE_PREBUILD_minimal ?= /bin/true

VERSIONS_go ?=		$(call eol_versions,go)
VARIANT_go ?=		$(VARIANT)
$(foreach goversion, $(VERSIONS_go), $(eval CONTAINER_go-$(goversion) = golang:$(goversion)-$(VARIANT_go)))
CONFIGURE_go ?=		go --go-path=$$GOPATH
INSTALL_go ?=		go-install-src libunit-install
RUN_go ?=			/bin/true
MODULE_PREBUILD_go ?= /bin/true

VERSIONS_java ?=	$(call eol_versions,java)
VARIANT_java ?=		resolute
$(foreach javaversion, $(VERSIONS_java), $(eval CONTAINER_java-$(javaversion) = eclipse-temurin:$(javaversion)-jdk-$(VARIANT_java)))
CONFIGURE_java ?=	java --jars=/usr/share/unit-jsc-common/
INSTALL_java ?=		java-shared-install java-install
RUN_java ?=	 		rm -rf /root/.m2
MODULE_PREBUILD_java ?= /bin/true

VERSIONS_node ?=	$(call eol_versions,node)
VARIANT_node ?=		$(VARIANT)
$(foreach nodeversion, $(VERSIONS_node), $(eval CONTAINER_node-$(nodeversion) = node:$(nodeversion)-$(VARIANT_node)))
CONFIGURE_node ?=	nodejs --node-gyp=/usr/local/bin/node-gyp
INSTALL_node ?=		node node-install libunit-install
RUN_node ?=			rm -rf /root/.cache/ \&\& rm -rf /root/.npm
MODULE_PREBUILD_node ?=	npm -g install node-gyp

VERSIONS_perl ?=	$(call eol_versions,perl)
VARIANT_perl ?=		$(VARIANT)
$(foreach perlversion, $(VERSIONS_perl), $(eval CONTAINER_perl-$(perlversion) = perl:$(perlversion)-$(VARIANT_perl)))
CONFIGURE_perl ?=	perl
INSTALL_perl ?=		perl-install
RUN_perl ?=			/bin/true
MODULE_PREBUILD_perl ?=	/bin/true

VERSIONS_php ?=		$(call eol_versions,php)
VARIANT_php ?=		cli-$(VARIANT)
# The official php images are thread-safe (ZTS) only from PHP 8.6.  A PHP
# version with "nts_base" in pkg/eol.json takes that non-thread-safe base
# (built by .github/workflows/php-nts-base.yml) for php-<version>, and
# "zts_variant" adds php-<version>-zts FROM the official, ZTS image.
php_nts_base = $(shell jq -r --arg v '$(1)' '.runtimes.php[] | select(.version == $$v) | .nts_base // empty' $(EOL_JSON))
VERSIONS_php_zts ?=	$(shell jq -r '.runtimes.php[] | select(.zts_variant == true) | .version' $(EOL_JSON) | tr '\n' ' ')
$(foreach phpversion, $(VERSIONS_php), $(eval CONTAINER_php-$(phpversion) = $(or $(call php_nts_base,$(phpversion)),php:$(phpversion)-$(VARIANT_php))))
$(foreach phpversion, $(VERSIONS_php_zts), $(eval CONTAINER_php-$(phpversion)-zts = php:$(phpversion)-$(VARIANT_php)))
CONFIGURE_php ?=	php
INSTALL_php ?=		php-install
# The ini fragment hardens every PHP application in the image, including the ones
# a user adds later through the control API.  The value goes through sed, so the
# ampersands are escaped and the quotes are double: a single quote closes
# the shell quoting of the sed expression.
PHP_INI_FRAGMENT = session.upload_progress.enabled = 0
RUN_php ?=			ldconfig \&\& mkdir -p /usr/local/etc/php/conf.d \&\& echo "$(PHP_INI_FRAGMENT)" > /usr/local/etc/php/conf.d/zz-freeunit-security.ini
MODULE_PREBUILD_php ?= /bin/true

VERSIONS_python ?=  $(call eol_versions,python)
VARIANT_python ?=	$(VARIANT)
$(foreach pythonversion, $(VERSIONS_python), $(eval CONTAINER_python-$(pythonversion) = python:$(pythonversion)-$(VARIANT_python)))
$(foreach pythonversion, $(VERSIONS_python), $(eval CONTAINER_python-$(pythonversion)-slim = python:$(pythonversion)-slim-$(VARIANT_python)))
CONFIGURE_python ?=	python --config=/usr/local/bin/python3-config
INSTALL_python ?=	python3-install
RUN_python ?=		/bin/true
MODULE_PREBUILD_python ?= /bin/true

VERSIONS_ruby ?=	$(call eol_versions,ruby)
VARIANT_ruby ?=		$(VARIANT)
$(foreach rubyversion, $(VERSIONS_ruby), $(eval CONTAINER_ruby-$(rubyversion) = ruby:$(rubyversion)-$(VARIANT_ruby)))
CONFIGURE_ruby ?=	ruby
INSTALL_ruby ?=		ruby-install
RUN_ruby ?=			gem install rack \&\& rm -rf /root/.local
MODULE_PREBUILD_ruby ?=	/bin/true

VERSIONS_wasm ?=
CONTAINER_wasm ?= debian:$(VARIANT)-slim
CONFIGURE_wasm ?= wasm --include-path=\`pwd\`/pkg/contrib/wasmtime/artifacts/include --lib-path=/usr/lib/\$$(dpkg-architecture -q DEB_HOST_MULTIARCH)/ \&\& ./configure wasm-wasi-component
INSTALL_wasm ?=   wasm-install wasm-wasi-component-install
RUN_wasm ?=       /bin/true

define MODULE_PREBUILD_wasm
make -C pkg/contrib .wasmtime \\\n \
\ \ \ \&\& install -pm 755 pkg/contrib/wasmtime/artifacts/lib/libwasmtime.so /usr/lib/\$$\(dpkg-architecture -q DEB_HOST_MULTIARCH\)/
endef

default:
	@echo "valid targets: all build dockerfiles library clean"

MODVERSIONS = $(foreach module, $(MODULES), $(foreach modversion, $(shell for v in $(VERSIONS_$(module)); do echo $$v; done | sort -r), $(module)-$(modversion)))
MODVERSIONS += $(foreach module, $(MODULES_SLIM), $(foreach modversion, $(shell for v in $(VERSIONS_$(module)); do echo $$v; done | sort -r), $(module)-$(modversion)-slim))
MODVERSIONS += $(foreach modversion, $(shell for v in $(VERSIONS_php_zts); do echo $$v; done | sort -r), php-$(modversion)-zts)
MODVERSIONS += wasm minimal

# Every Dockerfile of a PHP image.  The generated ones come from the template.
# The local ones are written by hand.
PHP_DOCKERFILES = $(wildcard Dockerfile.php-*) $(wildcard local/Dockerfile.php-*)

modname = $(shell echo $1 | /usr/bin/tr -d '.01234567890-' | sed 's/slim//; s/zts$$//')

dockerfiles: $(addprefix Dockerfile., $(MODVERSIONS))
build: $(addprefix build-, $(MODVERSIONS))

Dockerfile.%: ../../version ../../rust-toolchain.toml template.Dockerfile Makefile
	@echo "===> Building $@"
	cat template.Dockerfile | sed \
			-e 's,@@VERSION@@,$(VERSION),g' \
			-e 's,@@RUST_VERSION@@,$(RUST_VERSION),g' \
			-e 's,@@PATCHLEVEL@@,$(PATCHLEVEL),g' \
			-e 's,@@CONTAINER@@,$(CONTAINER_$*),g' \
			-e 's,@@CONFIGURE@@,$(CONFIGURE_$(call modname, $*)),g' \
			-e 's,@@INSTALL@@,$(INSTALL_$(call modname, $*)),g' \
			-e 's,@@RUN@@,$(RUN_$(call modname, $*)),g' \
			-e 's,@@MODULE_PREBUILD@@,$(MODULE_PREBUILD_$(call modname, $*)),g' \
			-e 's,@@MODULE@@,$*,g' \
			> $@

build-%: Dockerfile.%
	docker pull $(CONTAINER_$*)
	docker build --no-cache --build-arg UNIT_VERSION=$(VERSION) -t unit:$(VERSION)-$* -f Dockerfile.$* .
	touch $@

# The local Dockerfiles are written by hand, so their PHP ini fragment can
# drift from the value of RUN_php.  This target compares them.  The CI job
# runs it, so that a local image and a published image carry the same setting.
check:
	@for f in $(PHP_DOCKERFILES); do \
		grep -qF '$(PHP_INI_FRAGMENT)' "$$f" \
			|| { echo "pkg/docker: $$f does not carry the PHP ini fragment" >&2; \
			     exit 1; }; \
	done
	@echo "pkg/docker: every PHP Dockerfile carries the ini fragment"

# The check script reads the PHP version, the upload progress setting, the
# libbrotli1 version and the daemon version of one built image.  The caller
# names the image with IMAGE=<tag>.  The target passes the version of this
# Makefile as the expected daemon version.  PHP_TS=zts checks a
# php-<version>-zts image; the default is a non-thread-safe image.
PHP_TS ?= nts

verify:
	@if [ -z "$(IMAGE)" ]; then \
		echo "pkg/docker: the IMAGE variable is empty, name the image with IMAGE=<tag>" >&2; \
		exit 1; \
	fi
	./verify-php-cve.sh "$(IMAGE)" "$(VERSION)" "$(PHP_TS)"

# TODO(#milestone-1.35.8): uncomment and update GitFetch when publishing to
# Docker Hub Official Images.  Target date: 2026-08-28 (1.35.8 release).
#library:
#	@echo "# this file is generated via https://github.com/freeunitorg/freeunit/blob/$(shell git describe --always --abbrev=0 HEAD)/pkg/docker/Makefile"
#	@echo ""
#	@echo "Maintainers: FreeUnit Community <team@freeunit.org> (@freeunitorg)"
#	@echo "GitRepo: https://github.com/freeunitorg/freeunit.git"
#	@previous=""; \
#	 for mod in $(MODVERSIONS); do \
#		echo ""; \
#		modname="$$( echo $$mod | tr -d '.0123456789')"; \
#		modmajor="$${mod%%.*}"; \
#		if test "$${mod#*slim}" != "$$mod"; then \
#			modmajor="$${modmajor}-slim"; \
#		fi; \
#		TAGS="$$mod $$modmajor $$modname"; \
#		TAGS="$$(echo $$TAGS | tr " " "\n" | sort -u -r | tr "\n" "," | sed "s/,/, /g")"; \
#		if test "$${previous#*"$$modname"}" != "$$previous"; then \
#			echo "Tags: $(VERSION)-$$mod, $$mod"; \
#		else \
#			if [ "$$mod" = "minimal" ]; then \
#				echo "Tags: $(VERSION)-$$mod, $${TAGS%, }, latest"; \
#			else \
#				echo "Tags: $(VERSION)-$$mod, $${TAGS%, }"; \
#			fi; \
#		fi; \
#		echo "Architectures: amd64, arm64v8"; \
#		echo "GitFetch: refs/heads/master"; \
#		echo "GitCommit: $(shell git describe --always --abbrev=0 HEAD)"; \
#		echo "Directory: pkg/docker"; \
#		echo "File: Dockerfile.$$mod"; \
#		previous="$$previous $$modname"; \
#	done

diff: $(addprefix diff-, $(MODVERSIONS))

diff-%:
	@echo container-diff diff --type file daemon://$(CONTAINER_$*) daemon://unit:$(VERSION)-$*

all: $(addprefix Dockerfile., $(MODVERSIONS))

clean:
	rm -f $(filter-out $(wildcard Dockerfile.builder-*), $(wildcard Dockerfile.*))
	rm -f $(addprefix build-, $(MODVERSIONS))
	rm -rf build-logs

.PHONY: default build dockerfiles check verify clean
