<?php

/**
 * CHIM Gore - shared server state for CHIM: counters, cooldowns, the game's status report, the diagnostics log
 * (own table "log") and the reaction policy. Used by ChimGorePlugin and by web/index.php.
 *
 * Settings live in plugin.json. Real-time state (cooldowns, counters, the last game report) is in globalStore(),
 * like the plugins.chim_gore_settings rows of the CHIM (Legacy) version.
 */
declare(strict_types=1);

namespace ChimGore;

use Chim\Lib\Logger;
use Chim\Managers\PluginManager\Api\PluginContext;
use Throwable;

final class ChimGoreState
{
    public const LOG_KEEP = 2000;

    // globalStore() keys
    public const LAST_REFLECT = 'last_reflect_ts';
    public const LAST_CHIM_COMBAT = 'last_chim_combat_ts';
    public const STATS = 'stats';
    public const GAME_STATUS = 'game_status';
    public const GAME_STATUS_TS = 'game_status_ts';
    public const RECENT_GORE = 'recent_gore';
    public const ALLOWED_FIGHT = 'allowed_fight';
    // How long an allowed fight may be asked again of a follower without a new roll (real seconds).
    public const ALLOWED_FIGHT_SECONDS = 120;

    // The default of plugin.json settings.instruction, used when that setting was emptied. Keep both the same.
    public const DEFAULT_INSTRUCTION = '{NPC} reacts out loud to the most gruesome moment of the fight that just ended. If {NPC} did the cutting, they talk about their own blow in first person (proud, shocked, joking or grim, whatever fits them) and may say it to a nearby companion; otherwise they comment on what they saw. One or two short sentences, in character. Only mention injuries listed here. What happened: {DETAILS}';

    public const STAT_NAMES = ['stat_requests', 'stat_spoken', 'stat_enriched', 'stat_death_lines'];

    public static function get(PluginContext $context, string $key, mixed $default = 0): mixed
    {
        return $context->globalStore()->get($key, $default);
    }

    public static function set(PluginContext $context, string $key, mixed $value): void
    {
        $context->globalStore()->set($key, $value);
    }

    /** @return array<string, int> */
    public static function stats(PluginContext $context): array
    {
        $stats = $context->globalStore()->get(self::STATS, []);
        $out = [];
        foreach (self::STAT_NAMES as $name) {
            $out[$name] = (int) (is_array($stats) ? ($stats[$name] ?? 0) : 0);
        }
        return $out;
    }

    public static function increment(PluginContext $context, string $name): void
    {
        $stats = self::stats($context);
        $stats[$name] = ($stats[$name] ?? 0) + 1;
        $context->globalStore()->set(self::STATS, $stats);
    }

    // ---------------------------------------------------------------------------------------
    // Diagnostics log. source: server | game
    // ---------------------------------------------------------------------------------------

    public static function log(PluginContext $context, int $level, string $message, string $source = 'server'): void
    {
        if ($source === 'server') {
            $context->log($level, $message);
        }
        $name = [Logger::ERROR => 'error', Logger::WARN => 'warn', Logger::INFO => 'info', Logger::DEBUG => 'debug'][$level] ?? 'info';
        self::store($context, $source, $name, $message);
    }

    /** Stores one log row; logging must never break a game request. */
    public static function store(PluginContext $context, string $source, string $level, string $message): void
    {
        try {
            $database = $context->database();
            $database->execute(
                'INSERT INTO ' . $database->table('log') . ' (source, level, message) VALUES (?, ?, ?)',
                [substr($source, 0, 16), substr($level, 0, 16), mb_substr($message, 0, 1000)]
            );
            if (random_int(1, 50) === 1) {
                $database->execute(
                    'DELETE FROM ' . $database->table('log') . ' WHERE id <= (SELECT COALESCE(MAX(id), 0) - ? FROM '
                    . $database->table('log') . ')',
                    [self::LOG_KEEP]
                );
            }
        } catch (Throwable) {
        }
    }

    /** @return list<array<string, mixed>> oldest first */
    public static function fetchLog(PluginContext $context, int $limit = 200, ?string $source = null): array
    {
        $limit = max(1, min(self::LOG_KEEP, $limit));
        $database = $context->database();
        $where = $source !== null ? ' WHERE source = ?' : '';
        $rows = $database->fetchAll(
            'SELECT id, created_at, source, level, message FROM ' . $database->table('log') . $where . ' ORDER BY id DESC LIMIT ' . $limit,
            $source !== null ? [$source] : []
        );
        return array_reverse($rows);
    }

    public static function clearLog(PluginContext $context): void
    {
        $database = $context->database();
        $database->execute('DELETE FROM ' . $database->table('log'));
    }

    // ---------------------------------------------------------------------------------------
    // Game status (POST route "status" from CHIMGore.dll)
    // ---------------------------------------------------------------------------------------

    /** Stores a status report from CHIMGore.dll. Returns an error word or null. */
    public static function handleStatus(PluginContext $context, ?array $data): ?string
    {
        if (!is_array($data) || ($data['plugin'] ?? '') !== 'chim-gore') {
            return 'not_chim_gore';
        }
        $lines = is_array($data['log_lines'] ?? null) ? array_slice($data['log_lines'], -300) : [];
        unset($data['log_lines']);
        $status = [];
        foreach ($data as $key => $value) {
            if (is_string($key) && (is_scalar($value) || $value === null)) {
                $status[substr($key, 0, 64)] = is_string($value) ? mb_substr($value, 0, 300) : $value;
            }
        }
        self::set($context, self::GAME_STATUS, $status);
        self::set($context, self::GAME_STATUS_TS, time());
        foreach ($lines as $line) {
            if (!is_string($line) || trim($line) === '') {
                continue;
            }
            $level = 'info';
            if (preg_match('/\]\s*\[(error|warning|warn|info|debug|critical)\]/i', $line, $m)) {
                $level = strtolower($m[1]) === 'warning' ? 'warn' : strtolower($m[1]);
            }
            self::store($context, 'game', $level, $line);
        }
        return null;
    }

    /** @return array<string, mixed> */
    public static function gameStatus(PluginContext $context): array
    {
        $status = self::get($context, self::GAME_STATUS, []);
        return is_array($status) ? $status : [];
    }

    // ---------------------------------------------------------------------------------------
    // Gore of the current fight (for CHIM's own combat comment)
    // ---------------------------------------------------------------------------------------

    public static function rememberGore(PluginContext $context, string $sentence): void
    {
        $recent = self::get($context, self::RECENT_GORE, []);
        $recent = is_array($recent) ? $recent : [];
        $recent[] = ['ts' => time(), 'text' => mb_substr($sentence, 0, 500)];
        self::set($context, self::RECENT_GORE, array_slice($recent, -6));
    }

    /** Gory events of the last fight, oldest first. @return list<string> */
    public static function recentGore(PluginContext $context, int $seconds = 180, int $limit = 3): array
    {
        $recent = self::get($context, self::RECENT_GORE, []);
        $out = [];
        foreach (is_array($recent) ? $recent : [] as $row) {
            if (is_array($row) && (int) ($row['ts'] ?? 0) > time() - max(10, $seconds) && trim((string) ($row['text'] ?? '')) !== '') {
                $out[] = (string) $row['text'];
            }
        }
        return array_slice($out, -max(1, min(6, $limit)));
    }

    // ---------------------------------------------------------------------------------------
    // Reaction policy
    // ---------------------------------------------------------------------------------------

    /**
     * Applies enable/score/CHIM-overlap/cooldown/chance policy, as the CHIM (Legacy) server plugin does.
     * Returns [allowed, reason]; reason is a snake_case word the game shows in debug mode.
     *
     * @return array{0: bool, 1: string}
     */
    public static function decide(PluginContext $context, int $score, ?int $now = null): array
    {
        $now ??= time();
        if ($context->setting('enabled') !== true || $context->setting('reflect_after_combat') !== true) {
            return [false, 'disabled'];
        }
        if ($score < (int) $context->setting('min_score')) {
            return [false, 'score_below_minimum'];
        }
        $overlap = max(0, (int) $context->setting('skip_after_chim_combat_seconds'));
        if ($overlap > 0 && $now - (int) self::get($context, self::LAST_CHIM_COMBAT) < $overlap) {
            return [false, 'chim_already_commented'];
        }
        $cooldown = max(0, (int) $context->setting('cooldown_minutes')) * 60;
        if ($cooldown > 0 && $now - (int) self::get($context, self::LAST_REFLECT) < $cooldown) {
            return [false, 'cooldown'];
        }
        $chance = max(0, min(100, (int) $context->setting('chance')));
        if ($chance < 100 && random_int(1, 100) > $chance) {
            return [false, 'chance'];
        }
        return [true, 'ok'];
    }

    /** Remembers the fight a reaction was just allowed for, by its details. */
    public static function allowFight(PluginContext $context, string $details): void
    {
        self::set($context, self::ALLOWED_FIGHT, ['hash' => sha1($details), 'ts' => time()]);
    }

    /** Whether a reaction for these details was allowed within ALLOWED_FIGHT_SECONDS and not spoken yet. */
    public static function isAllowedFight(PluginContext $context, string $details, ?int $now = null): bool
    {
        $now ??= time();
        $allowed = self::get($context, self::ALLOWED_FIGHT, null);
        return is_array($allowed) && ($allowed['hash'] ?? null) === sha1($details) && $now - (int) ($allowed['ts'] ?? 0) < self::ALLOWED_FIGHT_SECONDS
            && $context->setting('enabled') === true && $context->setting('reflect_after_combat') === true;
    }

    public static function buildInstruction(PluginContext $context, string $npcName, string $details): string
    {
        $template = trim((string) $context->setting('instruction'));
        if ($template === '') {
            $template = self::DEFAULT_INSTRUCTION;
        }
        if (!str_contains($template, '{DETAILS}')) {
            $template .= ' What happened: {DETAILS}';
        }
        return strtr($template, ['{NPC}' => $npcName !== '' ? $npcName : 'The follower', '{DETAILS}' => $details]);
    }

    /** Human-readable reason. */
    public static function reasonText(string $reason): string
    {
        return [
            'ok' => 'allowed',
            'disabled' => 'reactions are turned off',
            'score_below_minimum' => 'not gory enough',
            'chim_already_commented' => 'CHIM already commented on this fight',
            'cooldown' => 'cooldown',
            'chance' => 'chance roll',
        ][$reason] ?? $reason;
    }

    // ---------------------------------------------------------------------------------------
    // Diagnostic file
    // ---------------------------------------------------------------------------------------

    /** @param list<string> $settingNames */
    public static function diagnosticReport(PluginContext $context, array $settingNames): string
    {
        $status = self::gameStatus($context);
        $statusTs = (int) self::get($context, self::GAME_STATUS_TS);
        $out = [];
        $out[] = 'CHIM Gore diagnostic report (CHIM plugin)';
        $out[] = 'Created: ' . gmdate('Y-m-d H:i:s') . ' UTC';
        $out[] = 'Server plugin version: ' . $context->version();
        $out[] = 'PHP: ' . PHP_VERSION;
        $out[] = '';
        $out[] = '== Game plugin (last report ' . ($statusTs > 0 ? gmdate('Y-m-d H:i:s', $statusTs) . ' UTC' : 'never') . ') ==';
        foreach ($status as $key => $value) {
            $out[] = sprintf('%-22s %s', $key . ':', is_bool($value) ? ($value ? 'true' : 'false') : (string) $value);
        }
        $out[] = '';
        $out[] = '== Settings ==';
        foreach ($settingNames as $name) {
            $value = $context->setting($name);
            $out[] = sprintf('%-32s %s', $name . ':', is_bool($value) ? ($value ? 'on' : 'off') : str_replace("\n", ' ', (string) $value));
        }
        $out[] = '';
        $out[] = '== State ==';
        foreach (self::stats($context) as $name => $value) {
            $out[] = sprintf('%-32s %d', $name . ':', $value);
        }
        $out[] = sprintf('%-32s %d', self::LAST_REFLECT . ':', (int) self::get($context, self::LAST_REFLECT));
        $out[] = sprintf('%-32s %d', self::LAST_CHIM_COMBAT . ':', (int) self::get($context, self::LAST_CHIM_COMBAT));
        $out[] = '';
        $out[] = '== Log (server and game, oldest first) ==';
        foreach (self::fetchLog($context, self::LOG_KEEP) as $row) {
            $out[] = sprintf('%s [%s/%s] %s', $row['created_at'] ?? '', $row['source'] ?? '', $row['level'] ?? '', $row['message'] ?? '');
        }
        $out[] = '';
        $out[] = 'Full game log: Documents\\My Games\\Skyrim Special Edition\\SKSE\\chim-gore.log';
        return implode("\n", $out) . "\n";
    }
}
