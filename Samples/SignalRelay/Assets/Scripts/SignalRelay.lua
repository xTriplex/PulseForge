local firstModule = nil
local secondModule = nil
local signalBeacon = nil
local beaconElapsed = 0.0
local firstPowered = false
local secondPowered = false
local secondsRemaining = 180.0
local score = 0
local roundState = "active"

local startX = -3.0
local startY = 0.55
local startZ = 0.0
local moveSpeed = 4.0
local interactRadiusSquared = 6.25

local function setHud()
    ui.set_text("a7120000-0000-4000-8000-000000000041", string.format("TIME %02d:%02d", math.floor(secondsRemaining / 60), math.floor(secondsRemaining % 60)))
    local poweredCount = (firstPowered and 1 or 0) + (secondPowered and 1 or 0)
    ui.set_text("a7120000-0000-4000-8000-000000000042", string.format("POWER MODULES  %d / 2    SCORE %03d", poweredCount, score))
    if roundState == "active" then
        ui.set_text("a7120000-0000-4000-8000-000000000043", poweredCount < 2 and "Restore both modules, then reach the red relay." or "Both modules are live. Activate the red relay.")
    elseif roundState == "won" then
        ui.set_text("a7120000-0000-4000-8000-000000000043", string.format("SIGNAL RESTORED  -  FINAL SCORE %03d  -  PRESS R", score))
    else
        ui.set_text("a7120000-0000-4000-8000-000000000043", string.format("TIME EXPIRED  -  FINAL SCORE %03d  -  PRESS R", score))
    end
end

local function resetRound()
    firstPowered = false
    secondPowered = false
    secondsRemaining = 180.0
    score = 0
    roundState = "active"
    entity:set_translation(startX, startY, startZ)
    if firstModule then firstModule:set_translation(-3.0, 0.55, 2.0) end
    if secondModule then secondModule:set_translation(3.0, 0.55, 2.0) end
    setHud()
end

local function isNear(target)
    if not target then return false end
    local x, _, z = entity:get_translation()
    local targetX, _, targetZ = target:get_translation()
    local dx = x - targetX
    local dz = z - targetZ
    return dx * dx + dz * dz <= interactRadiusSquared
end

function OnCreate()
    firstModule = scene.spawn_prefab("a7100000-0000-4000-8000-000000000021")
    secondModule = scene.spawn_prefab("a7100000-0000-4000-8000-000000000021")
    signalBeacon = scene.find_entity("a7110000-0000-4000-8000-000000000019")
    if firstModule then firstModule:set_translation(-3.0, 0.55, 2.0) end
    if secondModule then secondModule:set_translation(3.0, 0.55, 2.0) end
    resetRound()
end

function OnUpdate(deltaTime)
    beaconElapsed = beaconElapsed + deltaTime
    if signalBeacon then
        signalBeacon:set_translation(0.0, 2.4 + math.sin(beaconElapsed * 2.4) * 0.16, -1.0)
    end

    if roundState ~= "active" then
        if input.was_action_pressed("relay.retry") then resetRound() end
        return
    end

    secondsRemaining = math.max(0.0, secondsRemaining - deltaTime)
    local moveX, moveZ = input.get_vector("relay.move")
    local x, y, z = entity:get_translation()
    x = math.max(-6.0, math.min(6.0, x + moveX * moveSpeed * deltaTime))
    z = math.max(-5.0, math.min(5.0, z + moveZ * moveSpeed * deltaTime))
    entity:set_translation(x, y, z)

    if input.was_action_pressed("relay.interact") then
        if not firstPowered and isNear(firstModule) then
            firstPowered = true
            score = score + 50
            if firstModule then firstModule:play_audio() end
        elseif not secondPowered and isNear(secondModule) then
            secondPowered = true
            score = score + 50
            if secondModule then secondModule:play_audio() end
        elseif firstPowered and secondPowered then
            local relay = scene.find_entity("a7110000-0000-4000-8000-000000000017")
            if isNear(relay) then
                score = score + 100
                roundState = "won"
            end
        end
    end

    if secondsRemaining <= 0.0 and roundState == "active" then roundState = "lost" end
    setHud()
end
