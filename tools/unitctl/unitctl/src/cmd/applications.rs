use crate::requests::send_empty_body_deserialize_response;
use crate::unitctl::{ApplicationArgs, ApplicationCommands, UnitCtl};
use crate::{eprint_error, wait, UnitctlError};
use unit_client_rs::unit_client::UnitClient;

pub(crate) fn cmd(cli: &UnitCtl, args: &ApplicationArgs) -> Result<(), UnitctlError> {
    let clients: Vec<UnitClient> = wait::wait_for_sockets(cli)?
        .into_iter()
        .map(|sock| UnitClient::new(sock))
        .collect();

    for client in clients {
        let _ = match &args.command {
            ApplicationCommands::Restart { ref name } => client
                .restart_application(name)
                .map_err(|e| UnitctlError::UnitClientError { source: *e })
                .and_then(|r| args.output_format.write_to_stdout(&r)),

            ApplicationCommands::List {} => args
                .output_format
                .write_to_stdout(&send_empty_body_deserialize_response(
                    &client,
                    "GET",
                    "/config/applications",
                )?),
        }
        .map_err(|error| {
            eprint_error(&error);
            std::process::exit(error.exit_code());
        });
    }

    Ok(())
}
