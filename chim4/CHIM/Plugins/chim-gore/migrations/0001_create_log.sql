-- CHIM Gore: diagnostics log shown on the plugin page and in the diagnostic file (plugins.chim_gore_log in
-- CHIM (Legacy)). Runs in the plugin's own schema, plugin_chim_gore.
CREATE TABLE log (
    id BIGSERIAL PRIMARY KEY,
    created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
    source TEXT NOT NULL DEFAULT 'server',
    level TEXT NOT NULL DEFAULT 'info',
    message TEXT NOT NULL DEFAULT ''
);

CREATE INDEX log_source ON log (source, id);
