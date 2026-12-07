# mired's tests under its systemd user unit's sandbox, in a NixOS VM. The
# unit's [Service] settings, all but those about running it as a service,
# are applied with systemd-run to the test binary, so a system call or
# address family the unit blocks fails a test here rather than mired on
# someone's machine. `xmake verify` does the same with the debug tests,
# through the systemd user manager of the session it runs in.
#
# `mired` is a build with `installTests`, whose test binary and installed
# unit this runs.
{
  pkgs,
  mired,
}:
let
  # Succeeds only if opening an AF_INET socket fails, as the unit's
  # RestrictAddressFamilies=AF_UNIX makes it.
  refusesInet = pkgs.writers.writePython3 "refuses-inet" { } ''
    import socket

    try:
        socket.socket(socket.AF_INET)
    except OSError:
        pass
    else:
        raise SystemExit("an AF_INET socket was allowed")
  '';
in
pkgs.testers.runNixOSTest {
  name = "mired-sandbox";

  # Ten minutes rather than the default hour, so a hang fails soon, with
  # the test's own report.
  globalTimeout = 600;

  nodes.machine = {
    # Lingering starts the user's service manager without a login.
    users.users.tester = {
      isNormalUser = true;
      linger = true;
    };
  };

  testScript = ''
    import shlex

    unit = "${mired}/share/systemd/user/mired.service"

    # The unit's [Service] settings, all but those about running it as a
    # service: the same list as `xmake verify`'s.
    service_only = {"Type", "ExecStart", "Slice", "Restart", "RestartPreventExitStatus"}
    properties = []
    section = None
    with open(unit) as file:
        for line in file.read().splitlines():
            if line.startswith("[") and line.endswith("]"):
                section = line[1:-1]
            key, equals, _ = line.partition("=")
            if section == "Service" and equals and key.isalnum() and key not in service_only:
                properties.append(f"--property={line}")
    found = {p.removeprefix("--property=").partition("=")[0] for p in properties}
    missing = {"SystemCallFilter", "RestrictAddressFamilies"} - found
    assert not missing, f"{unit} has no {', '.join(sorted(missing))}"


    def sandboxed(*command):
        """A shell command that runs `command` as the user, in a transient
        service with the unit's settings."""
        run = [
            "systemd-run", "--user", "--wait", "--pipe", "--quiet",
            # As `xmake test` limits a run, so a hang fails with its output.
            "--property=RuntimeMaxSec=60",
            "--setenv=PATH=${pkgs.lib.makeBinPath [ pkgs.dbus ]}",
            "--setenv=MIRED_DIST_DIR=${../dist}",
            *properties,
            *command,
        ]
        as_user = f"XDG_RUNTIME_DIR=/run/user/{uid} {shlex.join(run)}"
        return f"su tester -c {shlex.quote(as_user)}"


    machine.wait_for_unit("multi-user.target")
    uid = machine.succeed("id -u tester").strip()
    machine.wait_for_unit(f"user@{uid}.service")
    # The settings take effect, so a run that passes was sandboxed.
    machine.succeed(sandboxed("${refusesInet}"))
    # The driver shows the run's output only if it fails. The last
    # `[ RUN ]` line then names the test that hung, if one did.
    machine.succeed(sandboxed(
        "${mired.installedTests}/libexec/installed-tests/mired/mired-test",
    ))
  '';
}
