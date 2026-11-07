-- mod-bot-tactics: gate duels ladder (bots and real players dueling at the Stormwind gate).
-- One row per character (guid = characters.guid). Written asynchronously by GateDuels.cpp after every duel,
-- loaded once at server start.
CREATE TABLE IF NOT EXISTS `mod_bot_tactics_gate_ladder` (
  `guid` INT UNSIGNED NOT NULL COMMENT 'characters.guid (bot or real player)',
  `is_player` TINYINT UNSIGNED NOT NULL DEFAULT 0 COMMENT '1 = real player',
  `wins` INT UNSIGNED NOT NULL DEFAULT 0,
  `losses` INT UNSIGNED NOT NULL DEFAULT 0,
  `rating` INT NOT NULL DEFAULT 1500 COMMENT 'Elo, start 1500, K = BotTactics.Gate.Ladder.K',
  `streak` INT UNSIGNED NOT NULL DEFAULT 0 COMMENT 'current win streak',
  `best_streak` INT UNSIGNED NOT NULL DEFAULT 0,
  `updated_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (`guid`),
  KEY `idx_rating` (`rating`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
