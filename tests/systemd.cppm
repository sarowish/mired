// A fake systemd user manager for tests: it listens on systemd/private in a
// runtime directory of its own, as the real one does, and answers ListJobs
// with the jobs a test gives it, or, told to, never answers.
//
//     test::Manager manager;
//     manager.set_jobs({{.unit = "graphical-session.target", .type = "stop"}});
//     test::run_with(loop, test_body(manager.runtime_dir()), manager.run());
export module mired.test.systemd;

import std;
import mired.event;

export namespace mired::test {

// A job the manager lists.
struct Job {
    std::string unit;
    // "start", "stop", "restart" and so on.
    std::string type;
};

class Manager {
public:
    // Makes its runtime directory and starts listening.
    Manager();
    // Removes the runtime directory.
    ~Manager();
    Manager(const Manager&) = delete;
    auto operator=(const Manager&) -> Manager& = delete;

    // Where its socket is, as systemd/private.
    auto runtime_dir() const -> const std::string&;

    auto set_jobs(std::vector<Job> jobs) -> void;

    // Takes calls but never answers them.
    auto ignore_calls() -> void;

    // Accepts the connection but never says anything on it, as a stuck
    // manager would: not even to authenticate the client.
    auto stay_silent() -> void;

    // Accepts a connection and serves it until it closes or this is stopped.
    auto run() -> event::Task<>;

    struct State;

private:
    std::unique_ptr<State> state_;
};

} // namespace mired::test
