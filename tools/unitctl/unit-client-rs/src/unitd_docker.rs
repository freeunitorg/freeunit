use std::collections::HashMap;
use std::fs::read_to_string;
use std::io::{self, BufRead, BufReader, Read};
use std::path::{PathBuf, MAIN_SEPARATOR};

use crate::control_socket_address::ControlSocket;
use crate::http1;
use crate::transport::{self, Connection};
use crate::unit_client::UnitClientError;
use crate::unitd_process::UnitdProcess;

use serde::de::DeserializeOwned;
use serde::ser::SerializeMap;
use serde::{Deserialize, Serialize, Serializer};

/// The Docker Engine API version unitctl asks for.  It is the version the
/// bollard crate asked for before.
const DOCKER_API_VERSION: &str = "/v1.53";

/// The Docker socket when DOCKER_HOST does not name one.
const DOCKER_DEFAULT_SOCKET: &str = "/var/run/docker.sock";

/// The members of a container list entry that unitctl reads.
#[derive(Clone, Debug, Default, Deserialize)]
struct ContainerSummary {
    #[serde(rename = "Id")]
    id: Option<String>,
    #[serde(rename = "Names")]
    names: Option<Vec<String>>,
    #[serde(rename = "Image")]
    image: Option<String>,
    #[serde(rename = "Command")]
    command: Option<String>,
    #[serde(rename = "Mounts")]
    mounts: Option<Vec<MountPoint>>,
}

#[derive(Clone, Debug, Default, Deserialize)]
struct MountPoint {
    #[serde(rename = "Source")]
    source: Option<String>,
    #[serde(rename = "Destination")]
    destination: Option<String>,
}

/// The members of a container inspection that unitctl reads.
#[derive(Clone, Debug, Default, Deserialize)]
struct ContainerInspectResponse {
    #[serde(rename = "Config")]
    config: Option<ContainerConfig>,
    #[serde(rename = "State")]
    state: Option<ContainerState>,
}

#[derive(Clone, Debug, Default, Deserialize)]
struct ContainerConfig {
    #[serde(rename = "Labels")]
    labels: Option<HashMap<String, String>>,
    #[serde(rename = "WorkingDir")]
    working_dir: Option<String>,
}

#[derive(Clone, Debug, Default, Deserialize)]
struct ContainerState {
    #[serde(rename = "Running")]
    running: Option<bool>,
    #[serde(rename = "Pid")]
    pid: Option<i64>,
}

#[derive(Debug, Deserialize)]
struct ContainerCreateResponse {
    #[serde(rename = "Id")]
    id: String,
    #[serde(rename = "Warnings", default)]
    warnings: Vec<String>,
}

/// One line of the progress stream of an image pull.
#[derive(Debug, Default, Deserialize)]
struct PullProgress {
    id: Option<String>,
    status: Option<String>,
    error: Option<String>,
}

/// A client of the Docker Engine API on a Unix domain socket.
///
/// The socket is DOCKER_HOST if that is a "unix://" address, and
/// /var/run/docker.sock otherwise, as with bollard's
/// connect_with_local_defaults().  A "tcp://" DOCKER_HOST was not used
/// before either.
struct Docker {
    socket: PathBuf,
}

impl Docker {
    /// Finds the Docker socket.  A socket file that does not exist is an
    /// error here, as in bollard, so that a host without Docker is not told
    /// so on every discovery.
    fn connect_with_local_defaults() -> Result<Docker, String> {
        let socket = std::env::var("DOCKER_HOST")
            .ok()
            .and_then(|host| host.strip_prefix("unix://").map(PathBuf::from))
            .unwrap_or_else(|| PathBuf::from(DOCKER_DEFAULT_SOCKET));

        if !socket.exists() {
            return Err(format!("Socket not found: {}", socket.display()));
        }

        Ok(Docker { socket })
    }

    /// Sends a request and returns the response once its status says it
    /// succeeded.  Any other status is an error carrying Docker's message.
    fn request(
        &self,
        method: &str,
        target: &str,
        body: Option<&serde_json::Value>,
    ) -> Result<http1::Response<Connection>, String> {
        let error = |error: io::Error| format!("{}: {}", self.socket.display(), error);

        let mut connection = transport::connect_unix(&self.socket).map_err(error)?;
        let body = body.map(|body| body.to_string().into_bytes()).unwrap_or_default();
        let target = format!("{}{}", DOCKER_API_VERSION, target);
        let headers: &[(&str, &str)] = if body.is_empty() {
            &[]
        } else {
            &[("Content-Type", "application/json")]
        };

        http1::write_request(
            &mut connection,
            &http1::Request {
                method,
                target: &target,
                host: "localhost",
                headers,
                body: &body,
            },
        )
        .map_err(error)?;

        let response = http1::read_response(connection, method).map_err(error)?;
        if (200..300).contains(&response.status) {
            return Ok(response);
        }

        // Docker answers an error with {"message": "..."}.
        let status = response.status;
        let body = response.into_body_bytes(0).map_err(error)?;
        let message = serde_json::from_slice::<serde_json::Value>(&body)
            .ok()
            .and_then(|body| body.get("message").and_then(|m| m.as_str()).map(str::to_string))
            .unwrap_or_else(|| String::from_utf8_lossy(&body).trim().to_string());

        Err(format!("Docker responded with status code {}: {}", status, message))
    }

    fn get_json<T: DeserializeOwned>(
        &self,
        method: &str,
        target: &str,
        body: Option<&serde_json::Value>,
    ) -> Result<T, String> {
        let response = self.request(method, target, body)?;
        let body = response
            .into_body_bytes(0)
            .map_err(|error| format!("{}: {}", self.socket.display(), error))?;

        serde_json::from_slice(&body).map_err(|error| format!("{}: {}", target, error))
    }

    fn list_containers(&self, query: &str) -> Result<Vec<ContainerSummary>, String> {
        self.get_json("GET", &format!("/containers/json{}", query), None)
    }

    fn inspect_container(&self, name: &str) -> Result<ContainerInspectResponse, String> {
        self.get_json("GET", &format!("/containers/{}/json", encode_query(name)), None)
    }

    /// Pulls an image and reports progress on stderr, one line for each
    /// layer whose status changes.
    fn create_image(&self, image: &str) -> Result<(), String> {
        let response = self.request(
            "POST",
            &format!("/images/create?fromImage={}", encode_query(image)),
            None,
        )?;
        report_pull_progress(response.body, &mut io::stderr())
            .map_err(|error| format!("{}: {}", self.socket.display(), error))
    }
}

/// Copies the progress of an image pull to `out`: a line when a layer
/// changes status, not one for every progress update.  An error line from
/// Docker is copied too.  A line that is not JSON is skipped.
fn report_pull_progress<R: Read, W: io::Write>(body: R, out: &mut W) -> io::Result<()> {
    let mut last_status: HashMap<String, String> = HashMap::new();

    for line in BufReader::new(body).lines() {
        let line = line?;
        let progress: PullProgress = match serde_json::from_str(&line) {
            Ok(progress) => progress,
            Err(_) => continue,
        };

        if let Some(error) = progress.error {
            writeln!(out, "> error: {}", error)?;
            continue;
        }

        let Some(status) = progress.status else { continue };
        let id = progress.id.unwrap_or_default();

        if last_status.get(&id) == Some(&status) {
            continue;
        }

        if id.is_empty() {
            writeln!(out, "> {}", status)?;
        } else {
            writeln!(out, "> {}: {}", id, status)?;
        }
        last_status.insert(id, status);
    }

    Ok(())
}

/// Percent-encodes a query value or a path segment: every byte but the
/// RFC 3986 unreserved characters.
fn encode_query(value: &str) -> String {
    let mut encoded = String::with_capacity(value.len());

    for byte in value.bytes() {
        if byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'.' | b'_' | b'~') {
            encoded.push(char::from(byte));
        } else {
            encoded.push_str(&format!("%{:02X}", byte));
        }
    }

    encoded
}

/// True if a container command runs unitd: one of its words, split on
/// single spaces, is "unitd".  A command with a line feed never matches.
/// This is what the regex "^(.* )?unitd( .*)?$" matched.
fn is_unitd_command(command: &str) -> bool {
    !command.contains('\n') && command.split(' ').any(|word| word == "unitd")
}

/// True if a cgroup file names a Docker container: "docker-" and then 64
/// ASCII letters or digits.  This is what the regex
/// "docker-([a-zA-Z0-9]{64})" matched.
fn names_docker_container(cgroup: &str) -> bool {
    cgroup.match_indices("docker-").any(|(start, prefix)| {
        let id = &cgroup.as_bytes()[start + prefix.len()..];
        id.len() >= 64 && id[..64].iter().all(u8::is_ascii_alphanumeric)
    })
}

#[derive(Clone, Debug)]
pub struct UnitdContainer {
    pub container_id: Option<String>,
    pub container_image: String,
    pub command: Option<String>,
    pub mounts: HashMap<PathBuf, PathBuf>,
    pub platform: String,
    details: Option<ContainerInspectResponse>,
}

impl From<&ContainerSummary> for UnitdContainer {
    fn from(ctr: &ContainerSummary) -> Self {
        // we assume paths from the docker api are absolute
        // they certainly have to be later...
        let mut mounts = HashMap::new();
        if let Some(mts) = &ctr.mounts {
            for i in mts {
                if let Some(ref src) = i.source {
                    if let Some(ref dest) = i.destination {
                        mounts.insert(PathBuf::from(dest.clone()), PathBuf::from(src.clone()));
                    }
                }
            }
        }

        UnitdContainer {
            container_id: ctr.id.clone(),
            container_image: format!(
                "{} (docker)",
                ctr.image.clone().unwrap_or(String::from("unknown container")),
            ),
            command: ctr.command.clone(),
            mounts: mounts,
            platform: String::from("Docker"),
            details: None,
        }
    }
}

impl From<&UnitdContainer> for UnitdProcess {
    fn from(ctr: &UnitdContainer) -> Self {
        let version = ctr.details.as_ref().and_then(|details| {
            details.config.as_ref().and_then(|conf| {
                conf.labels.as_ref().and_then(|labels| {
                    labels
                        .get("org.opencontainers.image.version")
                        .and_then(|version| Some(version.clone()))
                })
            })
        });
        let command = ctr.command.clone().and_then(|cmd| {
            Some(format!(
                "{}{} [{}{}]",
                "unit: main v",
                version.or(Some(String::from(""))).unwrap(),
                ctr.container_image,
                ctr.rewrite_socket(
                    cmd.strip_prefix("/usr/local/bin/docker-entrypoint.sh")
                        .or_else(|| Some(""))
                        .unwrap()
                        .to_string()
                )
            ))
        });
        let mut cmds = vec![];
        let _ = command.map_or((), |cmd| cmds.push(cmd));
        UnitdProcess {
            all_cmds: cmds,
            binary_name: ctr.container_image.clone(),
            process_id: ctr
                .details
                .as_ref()
                .and_then(|details| {
                    details
                        .state
                        .as_ref()
                        .and_then(|state| state.pid.and_then(|pid| Some(pid.clone() as u64)))
                })
                .or(Some(0 as u64))
                .unwrap(),
            executable_path: None,
            environ: vec![],
            working_dir: ctr.details.as_ref().and_then(|details| {
                details.config.as_ref().and_then(|conf| {
                    Some(
                        PathBuf::from(
                            conf.working_dir
                                .as_ref()
                                .map_or(String::new(), |dir| ctr.host_path(dir.clone())),
                        )
                        .into_boxed_path(),
                    )
                })
            }),
            child_pids: vec![],
            user: None,
            effective_user: None,
            container: Some(ctr.clone()),
        }
    }
}

impl Serialize for UnitdContainer {
    fn serialize<S>(&self, serializer: S) -> Result<S::Ok, S::Error>
    where
        S: Serializer,
    {
        // 5 = fields to serialize
        let mut state = serializer.serialize_map(Some(5))?;
        state.serialize_entry("container_id", &self.container_id)?;
        state.serialize_entry("container_image", &self.container_image)?;
        state.serialize_entry("command", &self.command)?;
        state.serialize_entry("mounts", &self.mounts)?;
        state.serialize_entry("platform", &self.platform)?;
        state.end()
    }
}

impl UnitdContainer {
    pub fn find_unitd_containers() -> Vec<UnitdContainer> {
        match Docker::connect_with_local_defaults() {
            Ok(docker) => Self::find_unitd_containers_with(&docker),
            Err(_) => vec![],
        }
    }

    fn find_unitd_containers_with(docker: &Docker) -> Vec<UnitdContainer> {
        match docker.list_containers("") {
            Err(e) => {
                eprintln!("Could not read docker instances: {}", e);
                vec![]
            }
            Ok(summary) => summary
                .into_iter()
                .filter(|ctr| is_unitd_command(ctr.command.as_deref().unwrap_or_default()))
                .map(|ctr| {
                    let mut c = UnitdContainer::from(&ctr);
                    if let Some(name) = ctr.names.as_ref().and_then(|names| names.first()) {
                        let name = name.strip_prefix('/').unwrap_or(name);
                        if let Ok(cir) = docker.inspect_container(name) {
                            c.details = Some(cir);
                        }
                    }
                    c
                })
                .collect(),
        }
    }

    pub fn host_path(&self, container_path: String) -> String {
        let cp = PathBuf::from(container_path);
        // get only possible mount points
        // sort to deepest mountpoint first
        // assumed deepest possible mount point takes precedence
        let mut keys = self
            .mounts
            .clone()
            .into_keys()
            .filter(|mp| cp.as_path().starts_with(mp))
            .collect::<Vec<_>>();
        keys.sort_by_key(|a| 0 as isize - a.ancestors().count() as isize);

        // either return translated path or original prefixed with "container"
        if keys.len() > 0 {
            let mut matches = self.mounts[&keys[0]].clone().join(
                cp.as_path()
                    .strip_prefix(keys[0].clone())
                    .expect("error checking path prefix"),
            );
            /* Observed on M1 Mac that Docker on OSX
             * adds a bunch of garbage to the mount path
             * converting it into a useless directory
             * that doesnt actually exist
             */
            if cfg!(target_os = "macos") {
                let mut abs = PathBuf::from(String::from(MAIN_SEPARATOR));
                let m = matches
                    .strip_prefix("/host_mnt/private")
                    .unwrap_or(matches.strip_prefix("/host_mnt").unwrap_or(matches.as_path()));
                // make it absolute again
                abs.push(m);
                matches = abs;
            }
            matches.to_string_lossy().to_string()
        } else {
            format!("<container>:{}", cp.display())
        }
    }

    pub fn rewrite_socket(&self, command: String) -> String {
        command
            .split(" ")
            .map(|tok| {
                if tok.starts_with("unix:") {
                    format!(
                        "unix:{}",
                        self.host_path(tok.strip_prefix("unix:").unwrap().to_string())
                    )
                } else {
                    tok.to_string()
                }
            })
            .collect::<Vec<_>>()
            .join(" ")
    }

    pub fn container_is_running(&self) -> Option<bool> {
        self.details
            .as_ref()
            .and_then(|details| details.state.as_ref().and_then(|state| state.running))
    }
}

/* deploys a new docker image of tag $image_tag.
 * mounts $socket to /var/run in the new container.
 * mounts $application read only to /www.
 * new container is on host network.
 *
 * ON SUCCESS returns vector of warnings from Docker API
 * ON FAILURE returns wrapped error from Docker API
 */
pub fn deploy_new_container(
    socket: ControlSocket,
    application: &String,
    application_read_only: bool,
    image: &String,
) -> Result<Vec<String>, UnitClientError> {
    let docker_error = |message: String| UnitClientError::UnitdDockerError { message };
    let docker = Docker::connect_with_local_defaults().map_err(docker_error)?;

    let mut mounts = vec![];
    // if a unix socket is specified, mounts its directory
    if socket.is_local_socket() {
        let mount_path = PathBuf::from(socket.clone()).as_path().to_string_lossy().to_string();
        mounts.push(serde_json::json!({
            "Type": "bind",
            "Source": mount_path,
            "Target": "/var/run",
        }));
    }
    // mount application dir
    mounts.push(serde_json::json!({
        "Type": "bind",
        "Source": application,
        "Target": "/www",
        "ReadOnly": application_read_only,
    }));

    // A failed pull is reported and is not fatal, as with bollard: an image
    // that exists only locally cannot be pulled, and the create below fails
    // if the image is still missing.
    if let Err(error) = docker.create_image(image) {
        eprintln!("> error: {}", error);
    }

    // create the new unit container
    let mut container_conf = serde_json::json!({
        "Image": image,
        "HostConfig": {
            "Mounts": mounts,
            "NetworkMode": "host",
        },
    });
    if let ControlSocket::TcpSocket(ref uri) = socket {
        let port = uri.port_u16().unwrap_or(80);
        // override port
        container_conf["Cmd"] = serde_json::json!([
            "unitd",
            "--no-daemon",
            "--control",
            format!("{}:{}", uri.host().unwrap_or_default(), port),
        ]);
    }

    let resp: ContainerCreateResponse = docker
        .get_json("POST", "/containers/create", Some(&container_conf))
        .map_err(docker_error)?;

    // create container gives us an ID
    // but start container requires a name
    let filters = serde_json::json!({ "id": [resp.id] }).to_string();
    let info = docker
        .list_containers(&format!("?all=true&filters={}", encode_query(&filters)))
        .map_err(docker_error)?;

    let name = match info.first() {
        None => return Err(docker_error("couldnt find new container".to_string())),
        Some(ctr) => match ctr.names.as_ref().and_then(|names| names.first()) {
            None => return Err(docker_error("new container has no name".to_string())),
            Some(name) => name.strip_prefix(MAIN_SEPARATOR).unwrap_or(name).to_string(),
        },
    };

    // start our container
    docker
        .request("POST", &format!("/containers/{}/start", encode_query(&name)), None)
        .and_then(|response| {
            response
                .into_body_bytes(0)
                .map_err(|error| format!("{}: {}", docker.socket.display(), error))
        })
        .map_err(docker_error)?;

    Ok(resp.warnings)
}

/* Returns either 64 char docker container ID or None */
pub fn pid_is_dockerized(pid: u64) -> bool {
    let cg_filepath = format!("/proc/{}/cgroup", pid);
    match read_to_string(cg_filepath) {
        Err(e) => {
            eprintln!("{}", e);
            false
        }
        Ok(contents) => names_docker_container(&contents),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn matches_a_unitd_command_as_the_regex_did() {
        for command in ["unitd", "unitd --no-daemon", "/sbin/tini -- unitd", "a unitd b"] {
            assert!(is_unitd_command(command), "{:?}", command);
        }
        for command in [
            "",
            "/usr/sbin/unitd",
            "unitd-debug",
            "xunitd",
            "a\nunitd",
            "unitd\t--no-daemon",
        ] {
            assert!(!is_unitd_command(command), "{:?}", command);
        }
    }

    #[test]
    fn finds_a_docker_container_id_as_the_regex_did() {
        let id = "0123456789abcdef".repeat(4);
        assert!(names_docker_container(&format!(
            "0::/system.slice/docker-{}.scope\n",
            id
        )));
        assert!(names_docker_container(&format!("docker-x docker-{}", id)));
        assert!(!names_docker_container(&format!("docker-{}", &id[..63])));
        assert!(!names_docker_container(&format!("docker-{}-{}", &id[..32], &id[..31])));
        assert!(!names_docker_container("0::/user.slice/user-1000.slice\n"));
    }

    #[test]
    fn reports_each_change_of_pull_status_once() {
        let stream = concat!(
            "{\"status\":\"Pulling from library/unit\",\"id\":\"latest\"}\n",
            "{\"status\":\"Pulling fs layer\",\"id\":\"abc\"}\n",
            "{\"status\":\"Downloading\",\"progressDetail\":{\"current\":1,\"total\":9},\"id\":\"abc\"}\n",
            "{\"status\":\"Downloading\",\"progressDetail\":{\"current\":5,\"total\":9},\"id\":\"abc\"}\n",
            "not json\n",
            "{\"status\":\"Pull complete\",\"id\":\"abc\"}\n",
            "{\"errorDetail\":{\"message\":\"boom\"},\"error\":\"boom\"}\n",
            "{\"status\":\"Status: Downloaded newer image for unit:latest\"}\n",
        );
        let mut out = Vec::new();
        report_pull_progress(stream.as_bytes(), &mut out).expect("writing to a vector");
        assert_eq!(
            String::from_utf8(out).unwrap(),
            "> latest: Pulling from library/unit\n> abc: Pulling fs layer\n> abc: Downloading\n\
             > abc: Pull complete\n> error: boom\n> Status: Downloaded newer image for unit:latest\n"
        );
    }

    /// The Docker calls go over a Unix domain socket.  A fake daemon answers
    /// the list with a chunked body and the inspection with Content-Length,
    /// and records what each request asked for.
    #[test]
    fn talks_to_the_docker_api_over_its_socket() {
        use std::io::Write;
        use std::os::unix::net::UnixListener;

        let dir = tempdir_for_test();
        let socket = dir.join("docker.sock");
        let listener = UnixListener::bind(&socket).expect("binding the fake daemon");

        let server = std::thread::spawn(move || {
            let mut requests = vec![];
            let list = r#"[{"Id":"c1","Names":["/unit1"],"Command":"unitd --no-daemon"},{}]"#;
            let (first, second) = list.split_at(20);
            let inspect = r#"{"State":{"Running":true,"Pid":42}}"#;
            let answers = [
                format!(
                    "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n{:x}\r\n{}\r\n{:x}\r\n{}\r\n0\r\n\r\n",
                    first.len(),
                    first,
                    second.len(),
                    second
                ),
                format!(
                    "HTTP/1.1 200 OK\r\nContent-Length: {}\r\n\r\n{}",
                    inspect.len(),
                    inspect
                ),
            ];
            for answer in answers {
                let (mut stream, _) = listener.accept().expect("accepting");
                let mut head = Vec::new();
                let mut reader = BufReader::new(stream.try_clone().unwrap());
                loop {
                    let mut line = String::new();
                    reader.read_line(&mut line).unwrap();
                    head.extend_from_slice(line.as_bytes());
                    if line == "\r\n" || line.is_empty() {
                        break;
                    }
                }
                requests.push(String::from_utf8(head).unwrap());
                stream.write_all(answer.as_bytes()).unwrap();
            }
            requests
        });

        let docker = Docker { socket: socket.clone() };
        let containers = UnitdContainer::find_unitd_containers_with(&docker);
        let requests = server.join().expect("the fake daemon");

        assert_eq!(containers.len(), 1);
        assert_eq!(containers[0].container_id.as_deref(), Some("c1"));
        assert_eq!(containers[0].container_is_running(), Some(true));
        assert_eq!(UnitdProcess::from(&containers[0]).process_id, 42);
        assert!(
            requests[0].starts_with("GET /v1.53/containers/json HTTP/1.1\r\n"),
            "{}",
            requests[0]
        );
        assert!(
            requests[1].starts_with("GET /v1.53/containers/unit1/json HTTP/1.1\r\n"),
            "{}",
            requests[1]
        );

        std::fs::remove_file(&socket).unwrap();
        std::fs::remove_dir(&dir).unwrap();
    }

    fn tempdir_for_test() -> PathBuf {
        let dir = std::env::temp_dir().join(format!("unitctl-docker-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn test_path_translation() {
        let mut mounts = HashMap::new();
        mounts.insert("/1/2/3/4/5/6/7".into(), "/0".into());
        mounts.insert("/root".into(), "/1".into());
        mounts.insert("/root/mid".into(), "/2".into());
        mounts.insert("/root/mid/child".into(), "/3".into());
        mounts.insert("/mid/child".into(), "/4".into());
        mounts.insert("/child".into(), "/5".into());
        mounts.insert("/var".into(), "/host_mnt/private/6".into());
        mounts.insert("/var/var".into(), "/host_mnt/7".into());

        let ctr = UnitdContainer {
            container_id: None,
            container_image: String::from(""),
            command: None,
            platform: "test".to_string(),
            details: None,
            mounts: mounts,
        };

        assert_eq!(
            "/3/c2/test".to_string(),
            ctr.host_path("/root/mid/child/c2/test".to_string())
        );
        assert_eq!(
            "<container>:/path/to/conf".to_string(),
            ctr.host_path("/path/to/conf".to_string())
        );
        if cfg!(target_os = "macos") {
            assert_eq!("/6/test".to_string(), ctr.host_path("/var/test".to_string()));
            assert_eq!("/7/test".to_string(), ctr.host_path("/var/var/test".to_string()));
        }
    }

    #[test]
    fn test_unix_sock_path_translate() {
        let mut mounts = HashMap::new();
        mounts.insert("/var/run".into(), "/tmp".into());

        let ctr = UnitdContainer {
            container_id: None,
            container_image: String::from(""),
            command: None,
            platform: "test".to_string(),
            details: None,
            mounts: mounts,
        };

        assert_eq!(
            ctr.rewrite_socket("unitd --no-daemon --control unix:/var/run/control.unit.sock".to_string()),
            "unitd --no-daemon --control unix:/tmp/control.unit.sock".to_string()
        );
    }
}
