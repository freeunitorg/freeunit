#!/bin/sh

set -e

WAITLOOPS=5
SLEEPSEC=1

# The loops below split the file lists on newlines only, with globbing off,
# so a name with a space or a glob character works.  A newline in a name
# does not.
NL='
'

# Prints the files in /docker-entrypoint.d/ that match $1, in the order of
# the directory, as 1.37.3 did: in name order, another .json file could stay
# after an update of the image.  Name order comes with 1.38.
list_files()
{
    /usr/bin/find /docker-entrypoint.d/ -type f -name "$1"
}

curl_put()
{
    RET=$(/usr/bin/curl -s -w '%{http_code}' -X PUT --data-binary @"$1" --unix-socket /var/run/control.unit.sock http://localhost/$2)
    RET_BODY=$(echo "$RET" | /bin/sed '$ s/...$//')
    RET_STATUS=$(echo "$RET" | /usr/bin/tail -c 4)
    if [ "$RET_STATUS" -ne "200" ]; then
        echo "$0: Error: HTTP response status code is '$RET_STATUS'"
        echo "$RET_BODY"
        return 1
    else
        echo "$0: OK: HTTP response status code is '$RET_STATUS'"
        echo "$RET_BODY"
    fi
    return 0
}

if [ "$1" = "unitd" ] || [ "$1" = "unitd-debug" ]; then
    # The base image sets JAVA_VERSION, such as "jdk-26.0.1+8".
    case "$JAVA_VERSION" in
        jdk-26*)
            echo "$0: Warning: the java-26 image is deprecated: Java 26 is past its end of life, and there will be no java-26 image of Unit 1.38; use java-27, or java-25 for long-term support"
            ;;
    esac

    if /usr/bin/find "/var/lib/unit/" -mindepth 1 -print -quit 2>/dev/null | /bin/grep -q .; then
        echo "$0: /var/lib/unit/ is not empty, skipping initial configuration..."
    else
        echo "$0: Launching Unit daemon to perform initial configuration..."
        /usr/sbin/$1 --control unix:/var/run/control.unit.sock

        for _ in $(/usr/bin/seq $WAITLOOPS); do
            if [ ! -S /var/run/control.unit.sock ]; then
                echo "$0: Waiting for control socket to be created..."
                /bin/sleep $SLEEPSEC
            else
                break
            fi
        done
        # even when the control socket exists, it does not mean unit has finished initialisation
        # this curl call will get a reply once unit is fully launched
        /usr/bin/curl -s -X GET --unix-socket /var/run/control.unit.sock http://localhost/

        if /usr/bin/find "/docker-entrypoint.d/" -mindepth 1 -print -quit 2>/dev/null | /bin/grep -q .; then
            echo "$0: /docker-entrypoint.d/ is not empty, applying initial configuration..."

            OLDIFS=$IFS
            IFS=$NL
            set -f

            echo "$0: Looking for certificate bundles in /docker-entrypoint.d/..."
            for f in $(list_files "*.pem"); do
                echo "$0: Uploading certificates bundle: $f"
                curl_put "$f" "certificates/$(basename "$f" .pem)"
            done

            echo "$0: Looking for JavaScript modules in /docker-entrypoint.d/..."
            for f in $(list_files "*.js"); do
                echo "$0: Uploading JavaScript module: $f"
                curl_put "$f" "js_modules/$(basename "$f" .js)"
            done

            echo "$0: Looking for configuration snippets in /docker-entrypoint.d/..."
            # Each .json file replaces the whole /config, so with several of
            # them only the last one stays.  Say which one it is.
            NCONFIGS=0
            for f in $(list_files "*.json"); do
                NCONFIGS=$((NCONFIGS + 1))
                LASTCONFIG=$f
            done
            if [ "$NCONFIGS" -gt 1 ]; then
                echo "$0: Warning: $NCONFIGS .json files found; each one replaces the whole configuration, so only the last one, $LASTCONFIG, stays"
                echo "$0: Warning: put the configuration into one .json file, or change parts of it from a .sh script"
                # Unit 1.38 applies the files in name order.
                NEXTCONFIG=$(list_files "*.json" | LC_ALL=C /usr/bin/sort | /usr/bin/tail -n 1)
                if [ "$NEXTCONFIG" != "$LASTCONFIG" ]; then
                    echo "$0: Warning: Unit 1.38 will apply the files in name order, so another one, $NEXTCONFIG, will stay"
                fi
            fi
            for f in $(list_files "*.json"); do
                echo "$0: Applying configuration $f";
                curl_put "$f" "config"
            done

            echo "$0: Looking for shell scripts in /docker-entrypoint.d/..."
            if [ "$(list_files "*.sh")" != "$(list_files "*.sh" | LC_ALL=C /usr/bin/sort)" ]; then
                echo "$0: Warning: the .sh files run in the order of the directory; Unit 1.38 will run them in name order; if the order matters, use one script"
            fi
            for f in $(list_files "*.sh"); do
                echo "$0: Launching $f";
                "$f"
            done

            # warn on filetypes we don't know what to do with
            for f in $(/usr/bin/find /docker-entrypoint.d/ -type f -not -name "*.sh" -not -name "*.json" -not -name "*.pem" -not -name "*.js"); do
                echo "$0: Ignoring $f";
            done

            IFS=$OLDIFS
            set +f
        else
            echo "$0: /docker-entrypoint.d/ is empty, creating 'welcome' configuration..."
            curl_put /usr/share/unit/welcome/welcome.json "config"
        fi

        echo "$0: Stopping Unit daemon after initial configuration..."
        kill -TERM "$(/bin/cat /var/run/unit.pid)"

        for _ in $(/usr/bin/seq $WAITLOOPS); do
            if [ -S /var/run/control.unit.sock ]; then
                echo "$0: Waiting for control socket to be removed..."
                /bin/sleep $SLEEPSEC
            else
                break
            fi
        done
        if [ -S /var/run/control.unit.sock ]; then
            kill -KILL "$(/bin/cat /var/run/unit.pid)"
            rm -f /var/run/control.unit.sock
        fi

        echo
        echo "$0: Unit initial configuration complete; ready for start up..."
        echo
    fi
fi

exec "$@"
