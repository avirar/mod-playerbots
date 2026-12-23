-- #########################################################
-- Playerbots - Add item usage texts (Keep / Future)
-- Localized for all WotLK locales (koKR, frFR, deDE, zhCN,
-- zhTW, esES, esMX, ruRU)
-- #########################################################

DELETE FROM ai_playerbot_texts WHERE name IN (
    'item_usage_keep',
    'item_usage_future'
);

DELETE FROM ai_playerbot_texts_chance WHERE name IN (
    'item_usage_keep',
    'item_usage_future'
);

INSERT INTO `ai_playerbot_texts`
    (`name`, `text`, `say_type`, `reply_type`,
     `text_loc1`, `text_loc2`, `text_loc3`, `text_loc4`,
     `text_loc5`, `text_loc6`, `text_loc7`, `text_loc8`)
VALUES
('item_usage_keep',
 'Keep',
 0, 0,
 '보관',
 'Conserver',
 'Behalten',
 '保留',
 '保留',
 'Conservar',
 'Conservar',
 'Хранить'),
('item_usage_future',
 'Future',
 0, 0,
 '향후',
 'Futur',
 'Später',
 '未来',
 '未來',
 'Futuro',
 'Futuro',
 'Будущее');
