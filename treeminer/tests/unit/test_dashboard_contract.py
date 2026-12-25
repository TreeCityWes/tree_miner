from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


def test_local_dashboard_is_read_only_and_has_an_explicit_bind():
    server = (ROOT / "src" / "LocalServer.cpp").read_text()

    assert "s_app.bindaddr(bind_address)" in server
    assert 'std::string dashboardBind = "127.0.0.1"' in (ROOT / "src" / "main.cpp").read_text()
    assert 'CROW_ROUTE(s_app, "/")' in server
    assert 'CROW_ROUTE(s_app, "/api/rig")' in server
    assert 'CROW_ROUTE(s_app, "/assets/hashfield.webp")' in server
    assert 'CROW_ROUTE(s_app, "/healthz")' in server
    assert "CROW_ROUTE(s_app, \"/api/rig\").methods" not in server
    assert "getConsoleUrl" in server
    assert "dashboardAdvertisedAddresses" in server
    assert "dashboardReadyMessage" in server
    assert 'dashboard.url' in (ROOT / "src" / "main.cpp").read_text()
    assert "getifaddrs" in server or "GetAdaptersAddresses" in server
    assert "isUnusableAdvertisedHost" in server
    assert 'host == "0.0.0.0"' in server
    assert "dashboardBindRequiresToken" not in server
    assert "setDashboardAuthToken" not in server
    assert "X-Dashboard-Token" not in server

    main = (ROOT / "src" / "main.cpp").read_text()
    assert '("dashboard-bind", po::value<std::string>()' in main
    assert '("dashboard-port", po::value<int>()' in main
    assert '("dashboard-token"' not in main
    assert 'configuredValue("dashboard_bind")' in main
    assert "isValidDashboardBind(dashboardBind)" in main
    assert "dashboardReadyMessage(dashboardBind)" in main
    assert 'std::thread serverThread(startServer, dashboardBind)' in main


def test_dashboard_bind_validation_uses_ip_literals_and_formats_ipv6_urls():
    server = (ROOT / "src" / "LocalServer.cpp").read_text()

    assert "inet_pton(AF_INET, address.c_str(), &ipv4)" in server
    assert "inet_pton(AF_INET6, address.c_str(), &ipv6)" in server
    assert 'bind_address == "0.0.0.0"' in server
    assert 'bind_address == "::"' in server
    assert "formatDashboardUrl" in server
    assert 'ipv6 ? "[" + host + "]" : host' in server


def test_dashboard_exposes_operator_language_and_live_fields():
    page = (ROOT / "src" / "DashboardPage.h").read_text()
    reporter = (ROOT / "src" / "StatReporter.cpp").read_text()

    assert "UPSTREAM OFFLINE" in page
    assert "Mining continues" not in page
    assert "exportSnapshot(snapshot)" in page
    assert "snapshot.identity" not in page
    assert "Q_XNM" in page and "Q_XUNI" in page
    assert "Combined throughput" in page
    assert "Export snapshot" in page
    assert "getMinerDashboardData" in reporter
    assert 'result["delivery"]' in reporter
    assert 'result["gpus"]' in reporter
    assert 'result["console"]' in reporter
    assert "getConsoleUrl(globalDashboardBind)" in reporter


def test_terminal_presentation_mode_is_explicit_and_animated():
    main = (ROOT / "src" / "main.cpp").read_text()
    terminal = (ROOT / "src" / "TerminalUi.cpp").read_text()

    assert '("display", po::value<std::string>()' in main
    assert 'displayMode = "logs"' in main
    assert 'displayMode == "prompt"' in main
    assert 'displayMode == "terminal"' in main
    assert "matrixRow" in terminal
    assert "M-units/s" in terminal
    assert "Q_XNM" in terminal and "Q_XUNI" in terminal
    assert "\\033[?1049h" in terminal
    assert "\\033[?1049l" in terminal

def test_readiness_and_statistics_defaults():
    main = (ROOT / "src" / "main.cpp").read_text()
    assert 'vm.count("upload-stats") && !vm.count("donotupload")' in main
    assert 'if (uploadStats)' in main
    assert 'CROW_ROUTE(s_app, "/readyz")' in (ROOT / "src" / "LocalServer.cpp").read_text()


def test_console_alerts_and_export():
    import subprocess
    page = (ROOT / "src" / "DashboardPage.h").read_text()
    helpers = page[page.index("function operatorAlert"):page.index("function render(data)")]
    subprocess.run(["node", "-"], check=True, text=True, input=helpers + """
        const assert = require('assert');
        const online = {network: 'online'}, offline = {network: 'offline'};
        assert.equal(operatorAlert({ready:true}, online)[0], '');
        assert.equal(operatorAlert({}, offline)[0], 'UPSTREAM OFFLINE');
        assert.equal(operatorAlert({ready:false}, online)[0], 'MINER NOT READY');
        assert.equal(operatorAlert({running:false}, offline)[0], 'MINER STOPPED');
        assert.equal(operatorAlert({fatal_durability_failure:true,running:false}, offline)[0], 'JOURNAL FAILURE');
        const data = {identity:{address:'private'},console:{open:'private'},engine:{ready:true},gpus:[]};
        assert.deepStrictEqual(JSON.parse(exportSnapshot(data)), {engine:{ready:true},gpus:[]});
    """)
