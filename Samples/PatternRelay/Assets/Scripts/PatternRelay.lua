local patterns = {
    { 1, 3, 2 },
    { 4, 2, 1, 3 },
    { 2, 4, 1, 3, 2 }
}
local padActions = {
    "pattern.pad.1",
    "pattern.pad.2",
    "pattern.pad.3",
    "pattern.pad.4"
}

local roundIndex = 1
local roundTime = 12.0
local phaseTime = 3.0
local score = 0
local streak = 0
local phase = "watch"
local result = "active"
local entered = {}

local function sequenceText(sequence)
    local values = {}
    for index, pad in ipairs(sequence) do values[index] = tostring(pad) end
    return table.concat(values, "   -   ")
end

local function enteredText()
    if #entered == 0 then return "INPUT  _  _  _  _  _" end
    local values = {}
    for index, pad in ipairs(entered) do values[index] = tostring(pad) end
    return "INPUT  " .. table.concat(values, "  ")
end

local function updateHud()
    local sequence = patterns[roundIndex]
    if result == "won" then
        ui.set_text("a7220000-0000-4000-8000-000000000041", "PATTERN MASTER")
        ui.set_text("a7220000-0000-4000-8000-000000000042", "THREE ROUNDS COMPLETE")
        ui.set_text("a7220000-0000-4000-8000-000000000043", enteredText())
    elseif result == "lost" then
        ui.set_text("a7220000-0000-4000-8000-000000000041", "SIGNAL LOST")
        ui.set_text("a7220000-0000-4000-8000-000000000042", "PRESS R TO TRY AGAIN")
        ui.set_text("a7220000-0000-4000-8000-000000000043", enteredText())
    elseif phase == "watch" then
        ui.set_text("a7220000-0000-4000-8000-000000000041", "WATCH THE SEQUENCE")
        ui.set_text("a7220000-0000-4000-8000-000000000042", sequenceText(sequence))
        ui.set_text("a7220000-0000-4000-8000-000000000043", "MEMORIZE IT  -  " .. string.format("%.1f", phaseTime))
    else
        ui.set_text("a7220000-0000-4000-8000-000000000041", "REPEAT IT")
        ui.set_text("a7220000-0000-4000-8000-000000000042", "?   ?   ?   ?   ?")
        ui.set_text("a7220000-0000-4000-8000-000000000043", enteredText())
    end

    ui.set_text("a7220000-0000-4000-8000-000000000044",
        string.format("ROUND %d / 3     TIME %.1f     SCORE %03d     STREAK %d", roundIndex, roundTime, score, streak))
end

local function resetGame()
    roundIndex = 1
    roundTime = 12.0
    phaseTime = 3.0
    score = 0
    streak = 0
    phase = "watch"
    result = "active"
    entered = {}
    updateHud()
end

local function acceptPad(pad)
    local sequence = patterns[roundIndex]
    local expected = sequence[#entered + 1]
    if pad ~= expected then
        result = "lost"
        streak = 0
        updateHud()
        return
    end

    entered[#entered + 1] = pad
    score = score + 10
    if #entered == #sequence then
        streak = streak + 1
        score = score + 100
        if roundIndex == #patterns then
            result = "won"
        else
            roundIndex = roundIndex + 1
            roundTime = 12.0
            phase = "watch"
            phaseTime = 3.0
            entered = {}
        end
    end
    updateHud()
end

function OnCreate()
    resetGame()
end

function OnUpdate(deltaTime)
    if result ~= "active" then
        if input.was_action_pressed("pattern.retry") then resetGame() end
        return
    end

    roundTime = math.max(0.0, roundTime - deltaTime)
    if roundTime <= 0.0 then
        result = "lost"
        streak = 0
        updateHud()
        return
    end

    if phase == "watch" then
        phaseTime = math.max(0.0, phaseTime - deltaTime)
        if phaseTime <= 0.0 then phase = "input" end
    else
        for pad, action in ipairs(padActions) do
            if input.was_action_pressed(action) then
                acceptPad(pad)
                return
            end
        end
    end
    updateHud()
end
