"""Every scenario: name -> function(ctx). Modules register with @scenario."""
SCENARIOS = {}


def scenario(name):
    def add(fn):
        assert name not in SCENARIOS
        SCENARIOS[name] = fn
        return fn
    return add


from . import http_api, stream, mcp, tools, printing, viewer, sims, cli, config  # noqa: E402,F401
