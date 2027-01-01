#!/usr/bin/make

include ../../version

DEFAULT_VERSION := $(NXT_VERSION)
DEFAULT_RELEASE := 1

VERSION ?= $(DEFAULT_VERSION)
RELEASE ?= $(DEFAULT_RELEASE)

# BRAND   — our package identity in dpkg/apt (Source/Package names, module names).
# RUNTIME — on-disk artifact naming: daemon binary ($(RUNTIME)d), state/log/pid
#           paths, control socket, unix user/group, systemd unit, and the
#           internal module-coupling virtual package ($(RUNTIME)-r<ver>).
# Defaults give a full rebrand (freeunitd, /var/lib/freeunit, the
# control.freeunit.sock socket, /usr/lib/freeunit/modules, the "freeunit"
# user/group and systemd unit) — the fork's own on-disk identity, still without
# touching src/. The rebrand covers the daemon and its state paths only; the
# libunit toolchain keeps upstream-stable names by design, so the unitc/setup-
# unit tools, the unitd.8 man page, the /usr/include/unit headers, libunit*
# libraries, and the compiled-in "Unit/" strings all stay "unit".
# Build a drop-in *replacement* for a stock "unit" install with
# RUNTIME=unit RUNDIR=/var/run: freeunit then adopts that runtime's config dir,
# socket path and systemd unit name so existing configs and automation keep
# working after the swap. This is a replacement, not coexistence: the packages
# declare Conflicts/Replaces against "unit" (see debian/control.in), so freeunit
# and upstream "unit" are never installed side by side.
BRAND   ?= freeunit
RUNTIME ?= freeunit
# BRAND_TITLE — human-readable product name for display strings (systemd unit
#               Description, init headers, install banners). dpkg/path names use
#               BRAND/RUNTIME; this is the prose label a user sees.
BRAND_TITLE ?= FreeUnit
# RUNDIR  — volatile runtime state dir for the control socket and pid file.
#           /var/run keeps the legacy socket location (a symlink to /run); set
#           RUNDIR=/run for the pure FHS path.
# HOMEPAGE — control "Homepage:" field. DOCS_URL — documentation URL shown in
#           the install banners. Both default to the fork; override to retarget.
RUNDIR   ?= /var/run
HOMEPAGE ?= https://freeunit.org
DOCS_URL ?= https://docs.freeunit.org

PACKAGE_VENDOR = FreeUnit Packaging <team@freeunit.org>

SRCDIR=	$(BRAND)-$(VERSION)

CODENAME = $(shell lsb_release -cs)

BUILD_DEPENDS_unit = build-essential debhelper devscripts fakeroot libxml2-utils lintian lsb-release xsltproc libssl-dev libpcre2-dev pkg-config clang llvm cargo rustc
BUILD_DEPENDS = $(BUILD_DEPENDS_unit)

MODULES=

# Shared install-banner command: PUT the module's example config over the
# control socket. Defined once here so the per-language Makefile.* banners stay
# in sync; the example config is installed as $(BRAND).config by the
# MODULE_PREINSTALL_* recipes, so the filename must track $(BRAND).
MODULE_CONFIG_PUT = sudo curl -X PUT --data-binary @$(BRAND).config --unix-socket $(RUNDIR)/control.$(RUNTIME).sock http://localhost/config

# TLS_MODULE=YES builds unitd without a TLS library and puts the OpenSSL code
# into a package of its own.  The default keeps OpenSSL in unitd.
TLS_MODULE ?= NO

# Ubuntu 24.04
ifeq ($(CODENAME),noble)
include Makefile.php
include Makefile.python312
include Makefile.go
include Makefile.perl
include Makefile.ruby
include Makefile.jsc-common
include Makefile.jsc11
include Makefile.jsc17
include Makefile.jsc21
include Makefile.wasm
endif

# Ubuntu 23.10
ifeq ($(CODENAME),mantic)
include Makefile.php
include Makefile.python311
include Makefile.python312
include Makefile.go
include Makefile.perl
include Makefile.ruby
include Makefile.jsc-common
include Makefile.jsc11
include Makefile.jsc17
include Makefile.jsc19
include Makefile.jsc20
include Makefile.jsc21
include Makefile.wasm
endif

# Ubuntu 22.04
ifeq ($(CODENAME),jammy)
include Makefile.php
include Makefile.python27
include Makefile.python310
include Makefile.go
include Makefile.perl
include Makefile.ruby
include Makefile.jsc-common
include Makefile.jsc11
include Makefile.jsc17
include Makefile.jsc18
include Makefile.wasm
endif

# Ubuntu 20.04
ifeq ($(CODENAME),focal)
include Makefile.php
include Makefile.python27
include Makefile.python38
include Makefile.go
include Makefile.perl
include Makefile.ruby
include Makefile.jsc-common
include Makefile.jsc11
include Makefile.wasm
endif

# Debian 13
ifeq ($(CODENAME),trixie)
include Makefile.php
include Makefile.php83
include Makefile.php84
include Makefile.php85
include Makefile.python312
include Makefile.python313
include Makefile.go
include Makefile.perl
include Makefile.ruby
include Makefile.jsc-common
include Makefile.jsc17
include Makefile.jsc21
include Makefile.wasm
endif

# Debian 12
ifeq ($(CODENAME),bookworm)
include Makefile.php
include Makefile.python311
include Makefile.go
include Makefile.perl
include Makefile.ruby
include Makefile.jsc-common
include Makefile.jsc17
include Makefile.wasm
endif

# Debian 11
ifeq ($(CODENAME),bullseye)
include Makefile.php
include Makefile.python27
include Makefile.python39
include Makefile.go
include Makefile.perl
include Makefile.ruby
include Makefile.jsc-common
include Makefile.jsc11
include Makefile.wasm
endif

ifeq ($(TLS_MODULE),YES)
include Makefile.tls-openssl
CONFIGURE_ARGS_TLS = --tls-module
UNIT_RECOMMENDS = $(BRAND)-$(MODULE_SUFFIX_$(TLS_OPENSSL))
else
CONFIGURE_ARGS_TLS = --openssl
endif

CONFIGURE_ARGS_COMMON=\
	--prefix=/usr \
	--statedir=/var/lib/$(RUNTIME) \
	--control="unix:$(RUNDIR)/control.$(RUNTIME).sock" \
	--runstatedir=$(RUNDIR) \
	--pid=$(RUNDIR)/$(RUNTIME).pid \
	--logdir=/var/log \
	--log=/var/log/$(RUNTIME).log \
	--tmpdir=/var/tmp \
	--user=$(RUNTIME) \
	--group=$(RUNTIME) \
	--tests \
	$(CONFIGURE_ARGS_TLS)

CONFIGURE_ARGS=\
	$(CONFIGURE_ARGS_COMMON) \
	--njs \
	--otel

export CR=\\n

default:
	@echo "valid targets: all modules unit $(addprefix unit-, $(MODULES)) test test-debug clean"

all: check-build-depends-all unit modules

modules: $(addprefix unit-, $(MODULES))

check-build-depends-%:
	@{ \
	case "$*" in \
		all) pkgs="$(BUILD_DEPENDS)" ;; \
		unit) pkgs="$(BUILD_DEPENDS_unit)" ;; \
		*) pkgs="$(BUILD_DEPENDS_unit) $(BUILD_DEPENDS_$*)" ;; \
	esac ; \
	not_installed= ; \
	for pkg in $${pkgs}; do \
		i=$$(dpkg-query -f '$${db:Status-Status}' -W $${pkg}:$$(dpkg --print-architecture) 2>/dev/null) ; \
		if [ $$? -ne 0 -o "$${i}" != "installed" ]; then \
			i=$$(dpkg-query -f '$${db:Status-Status}' -W $${pkg}:all 2>/dev/null) ; \
			if [ $$? -ne 0 -o "$${i}" != "installed" ]; then \
				not_installed="$${not_installed} $${pkg}" ; \
			fi; \
		fi ; \
	done ; \
	if test -n "$${not_installed}" ; then \
		echo "" >&2 ; \
		echo "The following packages are required in order to proceed:" >&2 ; \
		echo "" >&2 ; \
		echo $${not_installed} >&2 ; \
		echo "" >&2 ; \
		exit 1 ; \
	fi \
	}
	touch $@

debuild/$(SRCDIR)/debian:
	@{ \
	set -e ; \
	mkdir -p debuild/$(SRCDIR) ; \
	cp -pr debian debuild/$(SRCDIR) ; \
	D=debuild/$(SRCDIR)/debian ; \
	echo '11' > $$D/compat ; \
	mkdir -p $$D/source ; \
	echo '3.0 (quilt)' > $$D/source/format ; \
	cat debian/control.in | sed \
		-e "s#%%PACKAGE%%#$(BRAND)#g" \
		-e "s#%%RUNTIME%%#$(RUNTIME)#g" \
		-e "s#%%HOMEPAGE%%#$(HOMEPAGE)#g" \
		-e "s#%%PACKAGE_VENDOR%%#$(PACKAGE_VENDOR)#g" \
		-e "s#%%UNIT_VERSION%%#$(VERSION)#g" \
		-e "s#%%RECOMMENDS%%#$(UNIT_RECOMMENDS)#g" \
		-e "/^Recommends: *$$/d" \
	> $$D/control ; \
	cat debian/rules.in | sed \
		-e "s#%%PACKAGE%%#$(BRAND)#g" \
		-e "s#%%RUNTIME%%#$(RUNTIME)#g" \
		-e "s#%%CONFIGURE_ARGS%%#$(CONFIGURE_ARGS)#g" \
	> $$D/rules ; \
	chmod +x $$D/rules ; \
	[ -f $$D/dirs ] && sed -i -e "s#%%RUNTIME%%#$(RUNTIME)#g" $$D/dirs || true ; \
	[ -f $$D/unit.example.config ] && sed -i -e "s#%%PACKAGE%%#$(BRAND)#g" $$D/unit.example.config || true ; \
	: 'package-scoped helper files: debian/<package>.<ext> (keyed on BRAND)' ; \
	for f in postinst postrm preinst logrotate lintian-overrides ; do \
		s=$$D/freeunit.$$f ; [ -f $$s ] || continue ; \
		sed -i -e "s#%%PACKAGE%%#$(BRAND)#g" -e "s#%%RUNTIME%%#$(RUNTIME)#g" -e "s#%%RUNDIR%%#$(RUNDIR)#g" -e "s#%%DOCS_URL%%#$(DOCS_URL)#g" -e "s#%%BRAND_TITLE%%#$(BRAND_TITLE)#g" $$s ; \
		[ "$(BRAND).$$f" = "freeunit.$$f" ] || mv $$s $$D/$(BRAND).$$f ; \
	done ; \
	: 'init/default are resolved by dh_installinit --name=$(RUNTIME); stage as debian/$(BRAND).$(RUNTIME).<ext> so drop-in mode (RUNTIME != BRAND) finds them' ; \
	for f in init default ; do \
		s=$$D/freeunit.$$f ; [ -f $$s ] || continue ; \
		sed -i -e "s#%%PACKAGE%%#$(BRAND)#g" -e "s#%%RUNTIME%%#$(RUNTIME)#g" -e "s#%%RUNDIR%%#$(RUNDIR)#g" -e "s#%%DOCS_URL%%#$(DOCS_URL)#g" -e "s#%%BRAND_TITLE%%#$(BRAND_TITLE)#g" $$s ; \
		[ "$(BRAND).$(RUNTIME).$$f" = "freeunit.$$f" ] || mv $$s $$D/$(BRAND).$(RUNTIME).$$f ; \
	done ; \
	: 'service templates are named freeunit.unit.service as fixed source placeholders (NOT debhelper <pkg>.<name> form); the loop rewrites them to $(BRAND).$(RUNTIME).service' ; \
	for pair in "freeunit.unit.service $(BRAND).$(RUNTIME).service" \
	            "freeunit.unit-debug.service $(BRAND).$(RUNTIME)-debug.service" ; do \
		set -- $$pair ; s=$$D/$$1 ; d=$$D/$$2 ; [ -f $$s ] || continue ; \
		sed -i -e "s#%%RUNTIME%%#$(RUNTIME)#g" -e "s#%%RUNDIR%%#$(RUNDIR)#g" -e "s#%%BRAND_TITLE%%#$(BRAND_TITLE)#g" $$s ; \
		[ "$$s" = "$$d" ] || mv $$s $$d ; \
	done ; \
	for pair in "freeunit-dev.lintian-overrides $(BRAND)-dev.lintian-overrides" ; do \
		set -- $$pair ; s=$$D/$$1 ; d=$$D/$$2 ; [ -f $$s ] || continue ; \
		sed -i -e "s#%%PACKAGE%%#$(BRAND)#g" -e "s#%%RUNTIME%%#$(RUNTIME)#g" $$s ; \
		[ "$$s" = "$$d" ] || mv $$s $$d ; \
	done ; \
	}

# The head of a package's changelog must have the version of the source
# tarball.  On master changes.xml starts with the entries of the next
# release, so each changelog is taken from the entry of the "version" file.
debuild/$(SRCDIR)/debian/changelog: ../../docs/changes.xml | debuild/$(SRCDIR)/debian
	cd ../../docs && make ../build/unit.deb-changelog
ifneq ($(DEFAULT_VERSION)$(DEFAULT_RELEASE), $(VERSION)$(RELEASE))
	sed -n '/^unit ($(DEFAULT_VERSION)-/,$$p' \
		../../build/unit.deb-changelog | sed \
		-e "s/^unit ($(DEFAULT_VERSION)-$(DEFAULT_RELEASE)~/$(BRAND) ($(VERSION)-$(RELEASE)~/" \
		-e "s/^unit (/$(BRAND) (/" \
		-e "s#%%CODENAME%%#$(CODENAME)#g" \
		> debuild/$(SRCDIR)/debian/changelog
else
	sed -n '/^unit ($(DEFAULT_VERSION)-/,$$p' \
		../../build/unit.deb-changelog | sed \
		-e "s/^unit (/$(BRAND) (/" \
		-e "s#%%CODENAME%%#$(CODENAME)#g" \
		> debuild/$(SRCDIR)/debian/changelog
endif

# The source tarball holds only the files that git tracks under the paths
# in $files.  A new top-level file or directory that the build needs must
# be added there; the recipe fails if a listed path yields no files.
debuild/$(BRAND)_$(VERSION).orig.tar.gz: | debuild/$(SRCDIR)/debian
	cd ../.. && \
	files="LICENSE NOTICE CHANGES README.md CONTRIBUTING.md configure auto src \
		test tools version go pkg/contrib docs/man/man8/unitd.8.in" && \
	epoch=$${SOURCE_DATE_EPOCH:-`git log -1 --format=%ct 2>/dev/null || echo 0`} && \
	out=pkg/deb/debuild/$(SRCDIR).tar.gz && list=$$out.list && rm -f $$out $$list && \
	( git ls-files -z -- $$files 2>/dev/null || \
	  find $$files ! -type d -print0 | LC_ALL=C sort -z ) > $$list && \
	for f in $$files; do \
		tr '\0' '\n' < $$list | awk -v p="$$f" \
			'$$0 == p || index($$0, p "/") == 1 { n++ } END { exit !n }' || \
		{ echo "$@: no tracked files under $$f" >&2; rm -f $$list; exit 1; }; \
	done && \
	tar --null -T $$list --sort=name --mtime=@$$epoch --owner=0 --group=0 \
		--numeric-owner --mode='go+u,go-w' --transform "s#^#$(SRCDIR)/#" -cf - | \
	gzip -n > $$out && \
	if [ `tr -cd '\0' < $$list | wc -c` -ne `tar -tzf $$out | wc -l` ]; then \
		echo "$@: $$out is incomplete" >&2; rm -f $$out $$list; exit 1; \
	fi && \
	rm -f $$list
	mv debuild/$(SRCDIR).tar.gz debuild/$(BRAND)_$(VERSION).orig.tar.gz
	cd debuild && tar zxf $(BRAND)_$(VERSION).orig.tar.gz

unit: check-build-depends-unit debuild/$(BRAND)_$(VERSION).orig.tar.gz debuild/$(SRCDIR)/debian/changelog
	@echo "===> Building $@ package"
	cd debuild/$(SRCDIR) && debuild --preserve-envvar PATH --preserve-envvar RUSTUP_HOME -us -uc
	mkdir -p debs
	find debuild/ -maxdepth 1 -type f -exec cp {} debs/ \;
	ln -s debuild/$(SRCDIR)/build $@

debuild-%: debuild/$(BRAND)_$(VERSION).orig.tar.gz ../../docs/changes.xml
	mkdir $@
	cp debuild/$(BRAND)_$(VERSION).orig.tar.gz debuild-$*/$(BRAND)-$(MODULE_SUFFIX_$*)_$(VERSION).orig.tar.gz
	cd $@ && tar zxf $(BRAND)-$(MODULE_SUFFIX_$*)_$(VERSION).orig.tar.gz
	mkdir $@/$(SRCDIR)/debian
	echo '11' > $@/$(SRCDIR)/debian/compat
	mkdir $@/$(SRCDIR)/debian/source
	echo '3.0 (quilt)' > $@/$(SRCDIR)/debian/source/format
	cd ../../docs && make ../build/unit-$(MODULE_SUFFIX_$*).deb-changelog
ifneq ($(DEFAULT_VERSION)$(DEFAULT_RELEASE), $(VERSION)$(RELEASE))
	sed -n '/^unit-$(MODULE_SUFFIX_$*) ($(DEFAULT_VERSION)-/,$$p' \
		../../build/unit-$(MODULE_SUFFIX_$*).deb-changelog | sed \
		-e "s/^unit-$(MODULE_SUFFIX_$*) ($(DEFAULT_VERSION)-$(DEFAULT_RELEASE)~/$(BRAND)-$(MODULE_SUFFIX_$*) ($(VERSION)-$(RELEASE)~/" \
		-e "s/^unit-$(MODULE_SUFFIX_$*) (/$(BRAND)-$(MODULE_SUFFIX_$*) (/" \
		-e "s#%%CODENAME%%#$(CODENAME)#g" \
		> $@/$(SRCDIR)/debian/changelog
else
	sed -n '/^unit-$(MODULE_SUFFIX_$*) ($(DEFAULT_VERSION)-/,$$p' \
		../../build/unit-$(MODULE_SUFFIX_$*).deb-changelog | sed \
		-e "s/^unit-$(MODULE_SUFFIX_$*) (/$(BRAND)-$(MODULE_SUFFIX_$*) (/" \
		-e "s#%%CODENAME%%#$(CODENAME)#g" \
		> $@/$(SRCDIR)/debian/changelog
endif
	if [ -f debian.module/copyright.unit-$(MODULE_SUFFIX_$*) ]; then \
		cp debian.module/copyright.unit-$(MODULE_SUFFIX_$*) debuild-$*/$(SRCDIR)/debian/copyright ; \
	else \
		cp debian/copyright debuild-$*/$(SRCDIR)/debian/ ; \
	fi
	@{ \
	set -e ; \
	for src in $(MODULE_SOURCES_$*); do \
		sed -e "s#%%NAME%%#$(BRAND)-$(MODULE_SUFFIX_$*)#g" \
		    -e "s#%%PACKAGE%%#$(BRAND)#g" \
		    -e "s#%%RUNTIME%%#$(RUNTIME)#g" \
		    debian.module/$${src} > $@/$(SRCDIR)/debian/$${src} ; \
	done ; \
	definitions=`echo "$$MODULE_DEFINITIONS_$*" | sed -e ':a' -e 'N' -e '$$!ba' -e "s/\n/\$$CR/g"` ; \
	prebuild=`echo "$$MODULE_PREBUILD_$*" | sed -e ':a' -e 'N' -e '$$!ba' -e "s/\n/\$$CR/g"` ; \
	preinstall=`echo "$$MODULE_PREINSTALL_$*" | sed -e ':a' -e 'N' -e '$$!ba' -e "s/\n/\$$CR/g"` ; \
	postinstall=`echo "$$MODULE_POSTINSTALL_$*" | sed -e ':a' -e 'N' -e '$$!ba' -e "s/\n/\$$CR/g"` ; \
	post=`echo "$$MODULE_POST_$*" | sed -e ':a' -e 'N' -e '$$!ba' -e "s/\n/\$$CR/g"` ; \
	cat debian.module/$(if $(MODULE_NOARCH_$*),control-noarch.in,control.in) | sed \
                -e "s#%%NAME%%#$(BRAND)-$(MODULE_SUFFIX_$*)#g" \
                -e "s#%%OLDNAME%%#unit-$(MODULE_SUFFIX_$*)#g" \
                -e "s#%%PACKAGE%%#$(BRAND)#g" \
                -e "s#%%RUNTIME%%#$(RUNTIME)#g" \
                -e "s#%%SUMMARY%%#$(MODULE_SUMMARY_$*)#g" \
                -e "s#%%CODENAME%%#$(CODENAME)#g" \
                -e "s#%%UNIT_VERSION%%#$(VERSION)#g" \
                -e "s#%%UNIT_RELEASE%%#$(RELEASE)#g" \
                -e "s#%%VERSION%%#$(MODULE_VERSION_$*)#g" \
                -e "s#%%RELEASE%%#$(MODULE_RELEASE_$*)#g" \
                -e "s#%%HOMEPAGE%%#$(HOMEPAGE)#g" \
                -e "s#%%PACKAGE_VENDOR%%#$(PACKAGE_VENDOR)#g" \
                -e "s#%%MODULE_BUILD_DEPENDS%%#$(MODULE_BUILD_DEPENDS_$*)#g" \
                -e "s#%%MODULE_DEPENDS%%#$(MODULE_DEPENDS_$*)#g" \
        > $@/$(SRCDIR)/debian/control ; \
        cat debian.module/$(if $(MODULE_NOARCH_$*),rules-noarch.in,rules.in) | sed \
                -e "s#%%NAME%%#$(BRAND)-$(MODULE_SUFFIX_$*)#g" \
                -e "s#%%RUNTIME%%#$(RUNTIME)#g" \
                -e "s#%%CODENAME%%#$(CODENAME)#g" \
                -e "s#%%UNIT_VERSION%%#$(VERSION)#g" \
                -e "s#%%UNIT_RELEASE%%#$(RELEASE)#g" \
                -e "s#%%CONFIGURE_ARGS%%#$(CONFIGURE_ARGS_COMMON)#g" \
                -e "s#%%MODULE_CONFARGS%%#$(MODULE_CONFARGS_$*)#g" \
                -e "s#%%MODULE_MAKEARGS%%#$(MODULE_MAKEARGS_$*)#g" \
                -e "s#%%MODULE_INSTARGS%%#$(MODULE_INSTARGS_$*)#g" \
                -e "s#%%MODULE_DEFINITIONS%%#$${definitions}#g" \
                -e "s#%%MODULE_PREBUILD%%#$${prebuild}#g" \
                -e "s#%%MODULE_PREINSTALL%%#$${preinstall}#g" \
                -e "s#%%MODULE_POSTINSTALL%%#$${postinstall}#g" \
        > $@/$(SRCDIR)/debian/rules ; \
        cat debian.module/preinst.in | sed \
                -e "s#%%MODULE_POST%%#$$post#g" \
        > $@/$(SRCDIR)/debian/preinst ; \
        chmod +x $@/$(SRCDIR)/debian/rules ; \
	}

unit-%: check-build-depends-% | debuild-%
	@echo "===> Building $@ package"
	cd debuild-$*/$(SRCDIR) && debuild --preserve-envvar PATH --preserve-envvar RUSTUP_HOME -us -uc
	mkdir -p debs
	find debuild-$*/ -maxdepth 1 -type f -exec cp {} debs/ \;
	ln -s debuild-$*/$(SRCDIR)/build $@

test: unit modules
	@{ \
	for so in `find debuild-*/$(SRCDIR)/debian/build-unit/ -type f \( -name "*.so" -o -name "*.jar" \)`; do \
		soname=`basename $${so}` ; \
		test "$${soname}" = "java.unit.so" && continue ; \
		test -h debuild/$(SRCDIR)/debian/build-unit/build/lib/$${soname} || \
		ln -fs `pwd`/$${so} debuild/$(SRCDIR)/debian/build-unit/build/lib/$${soname} ; \
	done ; \
	( cd debuild/$(SRCDIR)/debian/build-unit && env python3 -m pytest --user=nobody $(PYTEST_ARGS) ) ; \
	}

test-debug: unit modules
	@{ \
	for so in `find debuild-*/$(SRCDIR)/debian/build-unit-debug/ -type f \( -name "*.so" -o -name "*.jar" \)`; do \
		soname=`basename $${so}` ; \
		test "$${soname}" = "java.unit.so" && continue ; \
		test -h debuild/$(SRCDIR)/debian/build-unit-debug/build/lib/$${soname} || \
		ln -fs `pwd`/$${so} debuild/$(SRCDIR)/debian/build-unit-debug/build/lib/$${soname} ; \
	done ; \
	( cd debuild/$(SRCDIR)/debian/build-unit-debug && env python3 -m pytest --user=nobody $(PYTEST_ARGS) ) ; \
	}

clean:
	rm -rf debuild debuild-* debs ../../build
	rm -f check-build-depends-*
	find . -maxdepth 1 -type l -delete

.PHONY: default all modules test test-debug clean

.SECONDARY: $(addprefix check-build-depends-, $(MODULES)) $(addprefix debuild-, $(MODULES))
