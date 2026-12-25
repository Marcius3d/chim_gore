<?php

/**
 * CHIM Gore - plugin page (Server Plugins -> CHIM Gore -> Open): status, counters and diagnostics.
 * The settings are not here: Server Plugins and the in-game Plugins window draw them from plugin.json.
 *
 * chim runs this file with $web (PluginWebRequest) and $context, inside its page shell.
 */
declare(strict_types=1);

use Chim\Lib\Logger;
use Chim\Managers\PluginManager\Api\PluginContext;
use Chim\Managers\PluginManager\Api\PluginWebRequest;
use ChimGore\ChimGoreState;

/** @var PluginWebRequest $web */
/** @var PluginContext $context */

$h = static fn ($value): string => htmlspecialchars((string) $value, ENT_QUOTES, 'UTF-8');
$settingNames = ['enabled', 'debug', 'use_ngd', 'use_df', 'log_each_event', 'enrich_death_line', 'reflect_after_combat',
    'include_player_kills', 'check_delay_seconds', 'reflect_delay_min_seconds', 'reflect_delay_max_seconds',
    'follower_range_units', 'max_summary_lines', 'enrich_chim_combat', 'chance', 'cooldown_minutes', 'min_score',
    'skip_after_chim_combat_seconds', 'instruction', 'include_gore'];

// Diagnostic file download
if (isset($_GET['download'])) {
    header('Content-Type: text/plain; charset=utf-8');
    header('Content-Disposition: attachment; filename="chim-gore-diagnostics-' . gmdate('Ymd-His') . '.txt"');
    echo ChimGoreState::diagnosticReport($context, $settingNames);
    return;
}

$message = '';
$error = '';
if ($web->method() === 'POST') {
    // A form from another web site is refused; this page's own forms are same-origin from any machine. Like chim's
    // SameOriginRequest: Sec-Fetch-Site when the browser sends it (not on plain-HTTP LAN addresses), else Origin or
    // Referer must match the scheme, host and port the request arrived on.
    $originOf = static function (string $url): ?string {
        $parts = parse_url($url);
        if (!is_array($parts) || isset($parts['user']) || isset($parts['pass'])) {
            return null;
        }
        $scheme = strtolower((string) ($parts['scheme'] ?? ''));
        $host = strtolower((string) ($parts['host'] ?? ''));
        if (!in_array($scheme, ['http', 'https'], true) || $host === '') {
            return null;
        }
        return $scheme . '://' . $host . ':' . ($parts['port'] ?? ($scheme === 'https' ? 443 : 80));
    };
    $https = strtolower((string) ($_SERVER['HTTPS'] ?? ''));
    $hostHeader = (string) ($_SERVER['HTTP_HOST'] ?? '');
    $expected = $hostHeader === '' || preg_match('/[\s\/\\\\?#@]/', $hostHeader) === 1 ? null
        : $originOf(($https !== '' && $https !== 'off' ? 'https' : 'http') . '://' . $hostHeader);
    $site = $_SERVER['HTTP_SEC_FETCH_SITE'] ?? null;
    $from = $_SERVER['HTTP_ORIGIN'] ?? $_SERVER['HTTP_REFERER'] ?? null;
    $sameOrigin = ($site === null || $site === 'same-origin') && $expected !== null
        && is_string($from) && $originOf($from) === $expected;
    $action = (string) ($_POST['action'] ?? '');
    if (!$sameOrigin) {
        $error = 'This form must be sent from the CHIM Gore page.';
    } elseif ($action === 'reset_cooldown') {
        ChimGoreState::set($context, ChimGoreState::LAST_REFLECT, 0);
        ChimGoreState::set($context, ChimGoreState::LAST_CHIM_COMBAT, 0);
        $message = 'Cooldown reset. The next qualifying fight can be commented on right away.';
    } elseif ($action === 'clear_log') {
        ChimGoreState::clearLog($context);
        $message = 'Diagnostics log cleared.';
        ChimGoreState::log($context, Logger::INFO, 'Diagnostics log cleared on the plugin page');
    }
}

$status = ChimGoreState::gameStatus($context);
$statusTs = (int) ChimGoreState::get($context, ChimGoreState::GAME_STATUS_TS);
$statusAge = $statusTs > 0 ? time() - $statusTs : null;
$gameOnline = $statusAge !== null && $statusAge < 90;
$stats = ChimGoreState::stats($context);
$lastTs = (int) ChimGoreState::get($context, ChimGoreState::LAST_REFLECT);
$cooldownLeft = max(0, $lastTs + (int) $context->setting('cooldown_minutes') * 60 - time());
$logSource = in_array($_GET['source'] ?? '', ['game', 'server'], true) ? $_GET['source'] : null;
$logRows = ChimGoreState::fetchLog($context, 150, $logSource);

$modRow = static function (bool $known, bool $loaded, string $version, string $extra = '') use ($h): string {
    if (!$known) {
        return '<span class="chim-gore__muted">unknown (no report from the game yet)</span>';
    }
    if (!$loaded) {
        return '<span class="chim-gore__bad">not installed</span>';
    }
    return '<span class="chim-gore__good">installed</span>' . ($version !== '' ? ' <span class="chim-gore__muted">v' . $h($version) . '</span>' : '') . $extra;
};
?>
<link rel="stylesheet" href="<?= $h($web->baseUrl) ?>style.css">
<div class="chim-gore">
  <p class="chim-gore__muted">Followers remember decapitations and severed limbs, and one of them reacts after the fight. Server plugin v<?= $h($context->version()) ?>.
    Settings are on <strong>Server Plugins</strong> (this plugin's <strong>Settings</strong>) and in game under CHIM menu &gt; <strong>Plugins</strong>.</p>
  <?php if ($message !== ''): ?><p class="chim-gore__msg chim-gore__msg--ok"><?= $h($message) ?></p><?php endif; ?>
  <?php if ($error !== ''): ?><p class="chim-gore__msg chim-gore__msg--err"><?= $h($error) ?></p><?php endif; ?>

  <section>
    <h2>Status</h2>
    <table>
      <tr><td>Game plugin (CHIMGore.dll)</td><td>
        <?php if ($statusTs === 0): ?><span class="chim-gore__bad">no report yet</span> <span class="chim-gore__muted">start the game and load a save</span>
        <?php elseif ($gameOnline): ?><span class="chim-gore__good">connected</span> <span class="chim-gore__muted">v<?= $h($status['version'] ?? '?') ?>, Skyrim <?= $h($status['game_version'] ?? '?') ?>, last report <?= (int) $statusAge ?> s ago</span>
        <?php else: ?><span class="chim-gore__muted">offline, last report <?= $h(gmdate('Y-m-d H:i', $statusTs)) ?> UTC</span><?php endif; ?>
      </td></tr>
      <tr><td>Next-Gen Decapitations</td><td><?= $modRow($statusTs > 0, !empty($status['ngd_loaded']), (string) ($status['ngd_version'] ?? ''), (!empty($status['ngd_loaded']) && empty($status['ngd_forms_ok'])) ? ' <span class="chim-gore__bad">(head forms missing, distance unavailable)</span>' : '') ?></td></tr>
      <tr><td>Dismembering Framework</td><td><?= $modRow($statusTs > 0, !empty($status['df_loaded']), (string) ($status['df_version'] ?? ''), !empty($status['df_loaded']) ? ' <span class="chim-gore__muted">(' . (int) ($status['df_nodes'] ?? 0) . ' limb nodes)</span>' : '') ?></td></tr>
      <tr><td>This session: kills checked / gory / saved to CHIM memory</td><td><?= (int) ($status['kills_seen'] ?? 0) ?> / <?= (int) ($status['gore_events'] ?? 0) ?> / <?= (int) ($status['logged_to_chim'] ?? 0) ?></td></tr>
      <tr><td>Reaction requests from the game / reactions spoken</td><td><?= $stats['stat_requests'] ?> / <?= $stats['stat_spoken'] ?></td></tr>
      <tr><td>CHIM's own combat comments enriched with gore</td><td><?= $stats['stat_enriched'] ?></td></tr>
      <tr><td>CHIM kill lines extended with gore</td><td><?= $stats['stat_death_lines'] ?></td></tr>
      <tr><td>Last reaction / cooldown left</td><td><?= $lastTs > 0 ? $h(gmdate('Y-m-d H:i:s', $lastTs) . ' UTC') : 'never' ?> / <?= $cooldownLeft > 0 ? $h(ceil($cooldownLeft / 60) . ' min') : 'none' ?></td></tr>
      <?php if (!empty($status['last_error'])): ?><tr><td>Last error in game</td><td class="chim-gore__bad"><?= $h($status['last_error']) ?></td></tr><?php endif; ?>
    </table>
    <form method="post" class="chim-gore__inline"><button type="submit" name="action" value="reset_cooldown">Reset Cooldown</button></form>
  </section>

  <section>
    <h2>Diagnostics</h2>
    <p class="chim-gore__muted">If something does not work, create a diagnostic file and send it with your report. It contains versions, settings, detected mods and the log below (no API keys or dialogue history).</p>
    <div class="chim-gore__inline">
      <a class="chim-gore__button" href="?download=1">Create Diagnostic File</a>
      <form method="post"><button type="submit" name="action" value="clear_log">Clear Log</button></form>
      <span class="chim-gore__muted">Show:</span>
      <a href="?">All</a> <a href="?source=game">Game</a> <a href="?source=server">Server</a>
    </div>
    <p class="chim-gore__muted">The complete game log is on the gaming PC: <code>Documents\My Games\Skyrim Special Edition\SKSE\chim-gore.log</code>. Turn on Debug Mode for more detail.</p>
    <div class="chim-gore__log"><?php if ($logRows === []): ?><span class="chim-gore__muted">No log entries yet.</span><?php endif; ?><?php foreach ($logRows as $row): ?><div class="chim-gore__log-<?= $h($row['level']) ?>"><span class="chim-gore__tag"><?= $h($row['source']) ?></span> <?= $h($row['source'] === 'game' ? $row['message'] : ($row['created_at'] . ' ' . $row['message'])) ?></div><?php endforeach; ?></div>
  </section>
</div>
