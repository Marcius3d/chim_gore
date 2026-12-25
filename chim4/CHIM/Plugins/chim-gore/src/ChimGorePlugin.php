<?php

/**
 * CHIM Gore - server half for CHIM. The CHIM (Legacy) version of the same plugin is the HerikaServer extension at
 * the repository root (prerequest.php, prompts.php, postrequest.php, api/, lib/).
 *
 * - plugin.chim-gore.gore events from CHIMGore.dll: added as a note to CHIM's own kill line for that victim, or
 *   stored as their own line so that everyone nearby sees them (game.event.received).
 * - Turns CHIMGore.dll asks for after a fight (CHIM_API.RequestTurn): chance / cooldown / score policy, then the
 *   configured instruction as a full turn (plugin.turn.requested).
 * - CHIM's own after-combat comment (turn kind companion) gets the fight's gore (dialogue.context.sections).
 * - Route POST status: status report and new log lines from CHIMGore.dll.
 */
declare(strict_types=1);

namespace ChimGore;

use Chim\Lib\Logger;
use Chim\Managers\PluginManager\Api\Hooks;
use Chim\Managers\PluginManager\Api\Payload\ApiResponse;
use Chim\Managers\PluginManager\Api\Payload\ContextSectionsPayload;
use Chim\Managers\PluginManager\Api\Payload\GameEventPayload;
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

    public function register(PluginRegistrar $registrar): void
    {
        $context = $registrar->context();

        $registrar->filter(Hooks::GAME_EVENT_RECEIVED, fn (GameEventPayload $event): GameEventPayload => $this->onGoreEvent($context, $event));
        $registrar->filter(Hooks::PLUGIN_TURN_REQUESTED, fn (TurnRequestedPayload $turn): TurnRequestedPayload => $this->answerTurn($context, $turn));
        $registrar->promptSection('chim_gore_fight', fn (ContextSectionsPayload $turn): array => $this->combatCommentLines($context),
            after: 'world', turnKinds: [TurnKind::COMPANION]);
        $registrar->route('POST', 'status', static function (PluginRoute $route) use ($context): ApiResponse {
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
        if ($victim === '' || $context->setting('enrich_death_line') !== true) {
            return $payload;
        }
        $goreTs = is_int($event['gamets'] ?? null) ? $event['gamets'] : null;
        try {
            foreach ($context->core()->events()->recent(self::KILL_EVENT_TYPES, 20) as $kill) {
                if ($goreTs !== null && $goreTs - $kill['gamets'] > self::KILL_WINDOW_GAMETS) {
                    break;  // newest first: every later kill is older still
                }
                $data = $kill['payload'];
                if (($data['action'] ?? null) !== 'killed' || strcasecmp(trim((string) ($data['target_name'] ?? '')), $victim) !== 0) {
                    continue;
                }
                if ($context->core()->events()->marks($kill['eventId'])['note'] ?? null) {
                    continue;  // this kill already carries a gore note
                }
                $note = mb_strlen($sentence) > self::MAX_NOTE ? mb_substr($sentence, 0, self::MAX_NOTE - 1) . '…' : $sentence;
                if ($context->core()->events()->annotate($kill['eventId'], $note)) {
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
        [$allowed, $reason] = ChimGoreState::decide($context, $score);
        if (!$allowed) {
            ChimGoreState::log($context, Logger::INFO, "Reaction for {$npc} skipped: " . ChimGoreState::reasonText($reason) . " (score {$score})");
            return $turn->skip($reason);
        }
        if ($details === '') {
            return $turn->skip('no_details');
        }
        ChimGoreState::set($context, ChimGoreState::LAST_REFLECT, time());
        ChimGoreState::increment($context, 'stat_spoken');
        ChimGoreState::log($context, Logger::INFO, "Reaction sent to CHIM for {$npc} (score {$score}): {$details}");
        return $turn->speak(ChimGoreState::buildInstruction($context, $npc, $details), ['length' => TurnRequestedPayload::FULL]);
    }

    /**
     * CHIM's own after-combat comment: remember that CHIM commented, so the CHIM Gore reaction does not talk over it,
     * and add this fight's gore to it.
     *
     * @return list<string>
     */
    private function combatCommentLines(PluginContext $context): array
    {
        if ($context->setting('enabled') !== true) {
            return [];
        }
        ChimGoreState::set($context, ChimGoreState::LAST_CHIM_COMBAT, time());
        if ($context->setting('enrich_chim_combat') !== true) {
            return [];
        }
        $gore = ChimGoreState::recentGore($context);
        if ($gore === []) {
            return [];
        }
        ChimGoreState::increment($context, 'stat_enriched');
        ChimGoreState::log($context, Logger::INFO, 'Added ' . count($gore) . " gore event(s) to CHIM's combat comment");
        return ['Gruesome details of this fight: ' . implode(' ', $gore), 'Mention the most gruesome moment in the comment.'];
    }
}
