<?php

/**
 * CHIM Gore - server half for CHIM. The CHIM (Legacy) version of the same plugin is the HerikaServer extension at
 * the repository root (prerequest.php, prompts.php, postrequest.php, api/, lib/).
 *
 * - plugin.chim-gore.gore events from CHIMGore.dll: added as a note to CHIM's own kill line for that victim, or
 *   stored as their own line so that everyone nearby sees them (game.event.received).
 * - Turns CHIMGore.dll asks for after a fight (CHIM_API.RequestTurn): chance / cooldown / score policy, then the
 *   configured instruction as a full turn (plugin.turn.requested).
 * - CHIM's own comment on the fight (turn kind companion, or the event comment after a mighty kill) gets the fight's
 *   gore (dialogue.context.sections). While it is spoken, the CHIM Gore reaction does not talk over it
 *   (dialogue.reply.text).
 * - plugin.turn.completed: counts the reactions that were spoken.
 * - Route POST status: status report and new log lines from the game (CHIMGore.dll).
 */
declare(strict_types=1);

namespace ChimGore;

use Chim\Lib\Logger;
use Chim\Managers\PluginManager\Api\Hooks;
use Chim\Managers\PluginManager\Api\Payload\ApiResponse;
use Chim\Managers\PluginManager\Api\Payload\ContextSectionsPayload;
use Chim\Managers\PluginManager\Api\Payload\GameEventPayload;
use Chim\Managers\PluginManager\Api\Payload\ReplyTextPayload;
use Chim\Managers\PluginManager\Api\Payload\TurnCompletedEvent;
use Chim\Managers\PluginManager\Api\Payload\TurnRequestedPayload;
use Chim\Managers\PluginManager\Api\PluginContext;
use Chim\Managers\PluginManager\Api\PluginInterface;
use Chim\Managers\PluginManager\Api\PluginRegistrar;
use Chim\Managers\PluginManager\Api\PluginRoute;
use Chim\Managers\PluginManager\Api\TurnKind;
use Throwable;

final class ChimGorePlugin implements PluginInterface
{
    private const GORE_EVENT = 'plugin.chim-gore.gore';
    // CHIM records kills as npc.action or player.action events with payload action "killed".
    private const KILL_EVENT_TYPES = ['npc.action', 'player.action'];
    private const MAX_NOTE = 300;
    // Only a kill this recent can get the note: 30 game minutes (a day is 10,000,000 gamets), about the 90 real
    // seconds of the CHIM (Legacy) version at the default timescale. An older kill of a same-named victim is left alone.
    private const KILL_WINDOW_GAMETS = 208333;
    // An event comment counts as CHIM's comment on the fight only while gore this recent (real seconds) is known.
    private const EVENT_COMMENT_GORE_SECONDS = 120;
    // The player's rid, as CHIM writes rids (8 hex digits). CHIM stores the player as {"player": true}.
    private const PLAYER_RID = '00000014';

    public function register(PluginRegistrar $registrar): void
    {
        $context = $registrar->context();

        $registrar->filter(Hooks::GAME_EVENT_RECEIVED, fn (GameEventPayload $event): GameEventPayload => $this->onGoreEvent($context, $event));
        $registrar->filter(Hooks::PLUGIN_TURN_REQUESTED, fn (TurnRequestedPayload $turn): TurnRequestedPayload => $this->answerTurn($context, $turn));
        $registrar->promptSection('chim_gore_fight', fn (ContextSectionsPayload $turn): array => $this->combatCommentLines($context, $turn->turnKind()),
            after: 'world', turnKinds: [TurnKind::COMPANION, TurnKind::EVENT_COMMENT]);
        // Like postrequest.php of the CHIM (Legacy) version: CHIM's own fight comment is being spoken. Each line is
        // stamped while the request runs, so the reaction policy sees it at once (dialogue.reply.completed is deferred).
        $registrar->filter(Hooks::DIALOGUE_REPLY_TEXT, static function (ReplyTextPayload $line) use ($context): ReplyTextPayload {
            if ($context->setting('enabled') === true && self::isFightComment($context, $line->turnKind())) {
                ChimGoreState::set($context, ChimGoreState::LAST_CHIM_COMBAT, time());
            }
            return $line;
        }, turnKinds: [TurnKind::COMPANION, TurnKind::EVENT_COMMENT]);
        $registrar->on(Hooks::PLUGIN_TURN_COMPLETED, static function (TurnCompletedEvent $turn) use ($context): void {
            if ($turn->eventType !== self::GORE_EVENT) {
                return;
            }
            if ($turn->status === TurnCompletedEvent::SPOKEN) {
                ChimGoreState::increment($context, 'stat_spoken');
                ChimGoreState::set($context, ChimGoreState::ALLOWED_FIGHT, null);
            }
            ChimGoreState::log($context, Logger::DEBUG, "Reaction turn {$turn->status}" . ($turn->reason ? " ({$turn->reason})" : ''));
        });
        $registrar->route('POST', 'status', static function (PluginRoute $route) use ($context): ApiResponse {
            // Only calls CHIM forwards from the game (CHIMGore.dll's callRoute; any game-side CallRoute passes too).
            // A direct call from a browser or another program could fake the game's state.
            if (!$route->fromGame()) {
                return new ApiResponse(403, ['ok' => false, 'error' => 'game_only']);
            }
            $error = ChimGoreState::handleStatus($context, $route->json());
            return $error === null ? new ApiResponse(200, ['ok' => true]) : new ApiResponse(400, ['ok' => false, 'error' => $error]);
        });
    }

    /**
     * A gore event from the game: add it to CHIM's kill line for that victim and drop the event, or let it be stored
     * as its own line. Either way it is remembered for CHIM's own combat comment.
     */
    private function onGoreEvent(PluginContext $context, GameEventPayload $payload): GameEventPayload
    {
        $event = $payload->event;
        if (($event['event_type'] ?? null) !== self::GORE_EVENT) {
            return $payload;
        }
        $fields = is_array($event['payload'] ?? null) ? $event['payload'] : [];
        $sentence = trim((string) ($fields['text'] ?? ''));
        $victim = trim((string) ($fields['victim'] ?? ''));
        if ($sentence === '') {
            return $payload;
        }
        ChimGoreState::rememberGore($context, $sentence);
        // include_gore (chim's switch for this event type in prompts) off: no note either.
        if ($victim === '' || $context->setting('enrich_death_line') !== true || $context->setting('include_gore') === false) {
            return $payload;
        }
        $goreTs = is_int($event['gamets'] ?? null) ? $event['gamets'] : null;
        $victimRid = self::normalRid($fields['victim_rid'] ?? null);
        $killerRid = null;
        foreach (is_array($event['characters_present'] ?? null) ? $event['characters_present'] : [] as $character) {
            if (is_array($character) && ($character['role'] ?? null) === 'killer') {
                $killerRid = self::normalRid($character['rid'] ?? null);
            }
        }
        try {
            $events = $context->core()->events();
            foreach (self::killsOf($events->recent(self::KILL_EVENT_TYPES, 20), $victim, $goreTs, $victimRid, $killerRid) as $eventId) {
                if ($events->marks($eventId)['note'] ?? null) {
                    continue;  // this kill already carries a gore note
                }
                $note = mb_strlen($sentence) > self::MAX_NOTE ? mb_substr($sentence, 0, self::MAX_NOTE - 1) . '…' : $sentence;
                if ($events->annotate($eventId, $note)) {
                    ChimGoreState::increment($context, 'stat_death_lines');
                    return $payload->drop();
                }
                break;
            }
        } catch (Throwable $exception) {
            ChimGoreState::log($context, Logger::WARN, 'Could not add the gore to the kill line: ' . $exception->getMessage());
        }
        return $payload;
    }

    /**
     * The event ids of CHIM's recent kill lines for this victim, newest first: core()->events()->recent() rows of
     * npc.action / player.action with payload action "killed" and target_name, within KILL_WINDOW_GAMETS of the gore.
     * A same-named victim is told apart by rid: the victim's own rid when the kill line lists its target, otherwise
     * the killer's. A kill line that can be checked by neither is left alone, so the gore is stored as its own line.
     *
     * @param list<array{eventId: int, gamets: int, charactersPresent?: array, payload: array}> $kills
     * @return list<int>
     */
    public static function killsOf(array $kills, string $victim, ?int $goreTs, ?string $victimRid = null, ?string $killerRid = null): array
    {
        $victimRid = self::normalRid($victimRid);
        $killerRid = self::normalRid($killerRid);
        $ids = [];
        foreach ($kills as $kill) {
            if ($goreTs !== null && $goreTs - (int) $kill['gamets'] > self::KILL_WINDOW_GAMETS) {
                break;  // newest first: every later kill is older still
            }
            $data = is_array($kill['payload'] ?? null) ? $kill['payload'] : [];
            if (($data['action'] ?? null) !== 'killed' || strcasecmp(trim((string) ($data['target_name'] ?? '')), $victim) !== 0) {
                continue;
            }
            $target = self::ridWithRole($kill, 'target');
            $sameKill = $victimRid !== null && $target !== null
                ? $target === $victimRid
                : $killerRid !== null && self::ridWithRole($kill, 'actor') === $killerRid;
            if ($sameKill) {
                $ids[] = (int) $kill['eventId'];
            }
        }
        return $ids;
    }

    /** The rid of the character with this role in a kill line's charactersPresent, or null when it is not listed. */
    private static function ridWithRole(array $kill, string $role): ?string
    {
        foreach (is_array($kill['charactersPresent'] ?? null) ? $kill['charactersPresent'] : [] as $character) {
            if (is_array($character) && ($character['role'] ?? null) === $role) {
                return ($character['player'] ?? null) === true ? self::PLAYER_RID : self::normalRid($character['rid'] ?? null);
            }
        }
        return null;
    }

    /** A rid as 8 upper-case hex digits, or null when the value is no rid. */
    private static function normalRid(mixed $rid): ?string
    {
        return is_string($rid) && preg_match('/^[0-9A-Fa-f]{1,8}$/', $rid) === 1 ? str_pad(strtoupper($rid), 8, '0', STR_PAD_LEFT) : null;
    }

    /**
     * The turn CHIMGore.dll asks for after a fight. The policy decides here, so the game hears the real outcome.
     */
    private function answerTurn(PluginContext $context, TurnRequestedPayload $turn): TurnRequestedPayload
    {
        if ($turn->name() !== 'gore') {
            return $turn->skip('unknown_event');
        }
        $score = max(0, min(1000, (int) ($turn->details['score'] ?? 0)));
        $details = trim((string) ($turn->details['details'] ?? ''));
        $npc = $turn->speakerName;
        ChimGoreState::increment($context, 'stat_requests');
        if ($details === '') {
            return $turn->skip('no_details');
        }
        // The fight allowed a moment ago, asked again of the same or the next follower because CHIM was busy: chance
        // and cooldown were already passed, like the 120 s reflect token of the CHIM (Legacy) version.
        if (ChimGoreState::isAllowedFight($context, $details)) {
            ChimGoreState::log($context, Logger::INFO, "Reaction for {$npc} asked again (score {$score})");
            return $turn->speak(ChimGoreState::buildInstruction($context, $npc, $details), ['length' => TurnRequestedPayload::FULL]);
        }
        [$allowed, $reason] = ChimGoreState::decide($context, $score);
        if (!$allowed) {
            ChimGoreState::log($context, Logger::INFO, "Reaction for {$npc} skipped: " . ChimGoreState::reasonText($reason) . " (score {$score})");
            return $turn->skip($reason);
        }
        $answer = $turn->speak(ChimGoreState::buildInstruction($context, $npc, $details), ['length' => TurnRequestedPayload::FULL]);
        ChimGoreState::set($context, ChimGoreState::LAST_REFLECT, time());
        ChimGoreState::allowFight($context, $details);
        ChimGoreState::log($context, Logger::INFO, "Reaction sent to CHIM for {$npc} (score {$score}): {$details}");
        return $answer;
    }

    /**
     * Whether a turn is CHIM's own comment on the fight: the after-combat comment (companion), or an event comment
     * while this fight's gore is fresh (CHIM's remark after a mighty kill, combatendmighty in CHIM (Legacy)). The
     * payload does not name the event of an event comment, so fresh gore stands for it.
     */
    private static function isFightComment(PluginContext $context, string $turnKind): bool
    {
        return $turnKind === TurnKind::COMPANION
            || ($turnKind === TurnKind::EVENT_COMMENT && ChimGoreState::recentGore($context, self::EVENT_COMMENT_GORE_SECONDS) !== []);
    }

    /**
     * CHIM's own comment on the fight gets this fight's gore, as facts: CHIM shows plugin sections as data, never as
     * instructions.
     *
     * @return list<string>
     */
    private function combatCommentLines(PluginContext $context, string $turnKind): array
    {
        if ($context->setting('enabled') !== true || $context->setting('enrich_chim_combat') !== true
            || $context->setting('include_gore') === false || !self::isFightComment($context, $turnKind)) {
            return [];
        }
        $gore = ChimGoreState::recentGore($context, $turnKind === TurnKind::EVENT_COMMENT ? self::EVENT_COMMENT_GORE_SECONDS : 180);
        if ($gore === []) {
            return [];
        }
        ChimGoreState::increment($context, 'stat_enriched');
        ChimGoreState::log($context, Logger::INFO, 'Added ' . count($gore) . " gore event(s) to CHIM's combat comment");
        return ['The most gruesome moments of this fight: ' . implode(' ', $gore)];
    }
}
