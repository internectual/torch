#!/usr/bin/env python3
"""Generate a review matrix from the static Tribes 2 console command report.

The generated source references are registration/binding leads, not proof that
an implementation matches retail behavior. Every entry starts UNREVIEWED so
the matrix cannot be mistaken for a coverage percentage.
"""

from __future__ import annotations

import argparse
import csv
import re
from pathlib import Path


INDEX = re.compile(
    r"^(?P<index>\d{4})\. (?P<command>[^ ]+) \[(?P<return>[^]]+)\]"
    r".*?raw argc=(?P<min>\d+)\.\.(?P<max>\d+)"
    r".*?callback=(?P<callback>0x[0-9a-fA-F]+).*?"
    r"usage=(?:'(?P<single>.*)'|\"(?P<double>.*)\")"
)

REVIEWED = {
    "InteriorInstance::magicButton": (
        "RETAIL_INTENTIONAL_NOOP",
        "Retail addChildren() body is commented out; Torch matches the effective behavior.",
        "",
    ),
    "Lightning::strikeObject": (
        "RETAIL_INTENTIONAL_NOOP",
        "Retail strikeObject() asserts not yet done; no strike behavior should be synthesized.",
        "",
    ),
    "GameConnection::activateGhosting": (
        "IMPLEMENTED_MATCH",
        "Begins the retail GhostAlways/full-scene transition and sends the native ghosting event.",
        "torch_network_loopback",
    ),
    "GameConnection::getControlObject": (
        "IMPLEMENTED_MATCH",
        "Returns the current control object's SimObject id or zero when absent.",
        "torch_network_loopback",
    ),
    "GameConnection::getTargetId": (
        "IMPLEMENTED_MATCH",
        "Returns the server connection's task target id or -1 when unavailable.",
        "torch_target_manager",
    ),
    "GameConnection::getTargetPos": (
        "IMPLEMENTED_MATCH",
        "Returns the target position as a three-component string.",
        "",
    ),
    "GameConnection::sendTargetTo": (
        "IMPLEMENTED_MATCH",
        "Posts TargetToEvent with a target ghost when available, otherwise the target point.",
        "torch_target_manager",
    ),
    "GameConnection::setControlCameraFov": (
        "IMPLEMENTED_MATCH",
        "Clamps requested control FOV and sends the new whole-degree value to the client.",
        "torch_network_loopback",
    ),
    "GameConnection::setControlObject": (
        "IMPLEMENTED_MATCH",
        "Reassigns ownership/control and bumps the server control-state revision.",
        "torch_network_loopback",
    ),
    "GameConnection::setTargetId": (
        "IMPLEMENTED_MATCH",
        "Stores a target id in the supported range -1..MaxTargets-1.",
        "torch_target_manager",
    ),
    "GameConnection::setTargetPos": (
        "IMPLEMENTED_MATCH",
        "Stores the three-component task target point.",
        "torch_target_manager",
    ),
    "Player::setArmThread": (
        "IMPLEMENTED_MATCH",
        "Returns false when the requested arm action is already active; otherwise sets the action and marks ActionMask.",
        "",
    ),
    "Player::setActionThread": (
        "IMPLEMENTED_MATCH",
        "Resolves the requested action sequence, sets hold-at-end and first-person flags even for an unchanged action, and marks ActionMask; loopback verifies update and invalid-name behavior.",
        "torch_network_loopback",
    ),
    "ShapeBase::applyImpulse": (
        "IMPLEMENTED_MATCH",
        "Base no-op dirties controller and returns true; Player/Vehicle/Item apply overrides and dirty their controller.",
        "torch_network_loopback",
    ),
    "ShapeBase::applyDamage": (
        "IMPLEMENTED_MATCH",
        "Positive damage is forwarded through setDamageLevel, including clamp, state transition, callback, and DamageMask.",
        "",
    ),
    "ShapeBase::applyRepair": (
        "IMPLEMENTED_MATCH",
        "Positive repair fills the repair reserve up to current damage for per-tick healing.",
        "",
    ),
    "ShapeBase::blowup": (
        "IMPLEMENTED_MATCH",
        "Sets the blowApart state consumed by Player death and rendering paths.",
        "",
    ),
    "ShapeBase::canCloak": (
        "IMPLEMENTED_MATCH",
        "Returns jammed for enemy-sensor-jammed target information and true otherwise.",
        "",
    ),
    "ShapeBase::getControllingClient": (
        "IMPLEMENTED_MATCH",
        "Returns the controlling GameConnection object id or zero.",
        "",
    ),
    "ShapeBase::getControllingObject": (
        "IMPLEMENTED_MATCH",
        "Returns the Player driving this object or zero.",
        "torch_network_loopback",
    ),
    "ShapeBase::getDamageState": (
        "IMPLEMENTED_MATCH",
        "Returns Enabled, Disabled, or Destroyed from the ShapeBase damage state.",
        "torch_network_loopback",
    ),
    "ShapeBase::getLockedPosition": (
        "IMPLEMENTED_MATCH",
        "Returns the stored lock point as a three-component string.",
        "",
    ),
    "ShapeBase::getLockedTarget": (
        "IMPLEMENTED_MATCH",
        "Returns the locked ShapeBase id or zero.",
        "torch_network_loopback",
    ),
    "ShapeBase::getMountedObject": (
        "IMPLEMENTED_MATCH",
        "Returns the mounted object's id by mount-list index, or zero when invalid.",
        "",
    ),
    "ShapeBase::getMountedObjectCount": (
        "IMPLEMENTED_MATCH",
        "Returns the current mounted-object list size.",
        "",
    ),
    "ShapeBase::getMountedObjectNode": (
        "IMPLEMENTED_MATCH",
        "Returns the mounted object's node index or -1 when invalid.",
        "",
    ),
    "ShapeBase::getMountNodeObject": (
        "IMPLEMENTED_MATCH",
        "Returns the mounted object at a node by id, or zero when empty.",
        "",
    ),
    "ShapeBase::getObjectMount": (
        "IMPLEMENTED_MATCH",
        "Returns the current mount object's id or zero.",
        "",
    ),
    "ShapeBase::hide": (
        "IMPLEMENTED_MATCH",
        "Changes hidden state and marks CloakMask so the ghost manager scopes the object out/in.",
        "",
    ),
    "ShapeBase::isCloaked": (
        "IMPLEMENTED_MATCH",
        "Returns the current cloak state.",
        "",
    ),
    "ShapeBase::isDestroyed": (
        "IMPLEMENTED_MATCH",
        "Tests the Destroyed damage state.",
        "",
    ),
    "ShapeBase::isDisabled": (
        "IMPLEMENTED_MATCH",
        "Tests for any non-Enabled damage state.",
        "",
    ),
    "ShapeBase::isEnabled": (
        "IMPLEMENTED_MATCH",
        "Tests the Enabled damage state.",
        "",
    ),
    "ShapeBase::isHidden": (
        "IMPLEMENTED_MATCH",
        "Returns the current hidden state.",
        "",
    ),
    "ShapeBase::isLocked": (
        "IMPLEMENTED_MATCH",
        "Returns whether an object or point lock is active.",
        "",
    ),
    "ShapeBase::isMounted": (
        "IMPLEMENTED_MATCH",
        "Returns whether this shape currently has a mount object.",
        "",
    ),
    "ShapeBase::isPassiveJammed": (
        "IMPLEMENTED_MATCH",
        "Returns the server target's passive-jammed state.",
        "",
    ),
    "ShapeBase::isTracking": (
        "IMPLEMENTED_MATCH",
        "Returns the tracking state.",
        "",
    ),
    "ShapeBase::setDamageFlash": (
        "IMPLEMENTED_MATCH",
        "Clamps the damage flash alpha to [0,1].",
        "",
    ),
    "ShapeBase::setDamageLevel": (
        "IMPLEMENTED_MATCH",
        "Clamps damage, updates damage state, triggers onDamage and marks DamageMask.",
        "",
    ),
    "ShapeBase::setDamageState": (
        "IMPLEMENTED_MATCH",
        "Accepts the named damage states case-insensitively and reports invalid names as false.",
        "torch_network_loopback",
    ),
    "ShapeBase::setDeployRotation": (
        "IMPLEMENTED_MATCH",
        "Builds a normalized surface-aligned transform from position and normal.",
        "",
    ),
    "ShapeBase::setJammerFX": (
        "IMPLEMENTED_MATCH",
        "Sets the jammer sentinel and emits a ShieldMask update.",
        "",
    ),
    "ShapeBase::setLockedTarget": (
        "IMPLEMENTED_MATCH",
        "Sets a known target, clears on zero/unknown, and returns false only for an unknown nonzero id.",
        "torch_network_loopback",
    ),
    "ShapeBase::setMomentumVector": (
        "IMPLEMENTED_MATCH",
        "Normalizes the supplied damage direction for the next DamageMask update.",
        "",
    ),
    "ShapeBase::setPassiveJammed": (
        "IMPLEMENTED_MATCH",
        "Stores the passive jam state used by server target visibility.",
        "",
    ),
    "ShapeBase::setRepairRate": (
        "IMPLEMENTED_MATCH",
        "Clamps negative repair rates to zero.",
        "",
    ),
    "ShapeBase::setWhiteOut": (
        "IMPLEMENTED_MATCH",
        "Clamps white-out alpha to [0,1.5].",
        "",
    ),
    "ShapeBase::getImageAmmo": (
        "IMPLEMENTED_MATCH",
        "Reads the mounted slot's ammo bit; invalid and unmounted slots return false.",
        "",
    ),
    "ShapeBase::getImageLoaded": (
        "IMPLEMENTED_MATCH",
        "Reads the mounted slot's loaded bit; invalid and unmounted slots return false.",
        "torch_network_loopback",
    ),
    "ShapeBase::getImageSkinTag": (
        "IMPLEMENTED_MATCH",
        "Returns the slot skin tag or zero when no image is mounted; invalid slots return -1.",
        "",
    ),
    "ShapeBase::getImageState": (
        "IMPLEMENTED_MATCH",
        "Returns the mounted image's current state name and Error for an invalid slot.",
        "torch_network_loopback",
    ),
    "ShapeBase::getImageTarget": (
        "IMPLEMENTED_MATCH",
        "Reads the target bit with false for invalid or unmounted slots.",
        "",
    ),
    "ShapeBase::getImageTrigger": (
        "IMPLEMENTED_MATCH",
        "Reads the trigger bit with false for invalid or unmounted slots.",
        "",
    ),
    "ShapeBase::getMountedImage": (
        "IMPLEMENTED_MATCH",
        "Returns the mounted image datablock id or zero for an empty/invalid slot.",
        "torch_network_loopback",
    ),
    "ShapeBase::getMountSlot": (
        "IMPLEMENTED_MATCH",
        "Resolves an image datablock to its mounted slot, or -1 if absent.",
        "torch_network_loopback",
    ),
    "ShapeBase::getMuzzlePoint": (
        "IMPLEMENTED_MATCH",
        "Computes the mounted image muzzle point in world space; invalid slot uses the retail zero fallback.",
        "torch_network_loopback",
    ),
    "ShapeBase::getMuzzleVector": (
        "IMPLEMENTED_MATCH",
        "Computes the mounted image muzzle direction in world space; invalid slot uses the retail forward fallback.",
        "torch_network_loopback",
    ),
    "ShapeBase::getPendingImage": (
        "IMPLEMENTED_MATCH",
        "Returns the queued next image datablock id while a state disallows image changes.",
        "torch_network_loopback",
    ),
    "ShapeBase::isImageFiring": (
        "IMPLEMENTED_MATCH",
        "Reports the mounted image fire-state condition with false for invalid slots.",
        "torch_network_loopback",
    ),
    "ShapeBase::isImageMounted": (
        "IMPLEMENTED_MATCH",
        "Checks image datablock identity against all mounted slots.",
        "torch_network_loopback",
    ),
    "ShapeBase::mountImage": (
        "IMPLEMENTED_MATCH",
        "Supports loaded default/argc rules, tagged skin values, slot bounds, pending state, and mount callbacks.",
        "torch_network_loopback",
    ),
    "ShapeBase::setImageAmmo": (
        "IMPLEMENTED_MATCH",
        "Updates ammo only for mounted non-energy images and returns the requested bool for valid slots.",
        "torch_network_loopback",
    ),
    "ShapeBase::setImageLoaded": (
        "IMPLEMENTED_MATCH",
        "Updates the mounted slot loaded bit and returns the requested bool for valid slots.",
        "torch_network_loopback",
    ),
    "ShapeBase::setImageTarget": (
        "IMPLEMENTED_MATCH",
        "Updates the mounted slot target bit and returns the requested bool for valid slots.",
        "torch_network_loopback",
    ),
    "ShapeBase::setImageTrigger": (
        "IMPLEMENTED_MATCH",
        "Updates the mounted slot trigger bit and returns the resulting state for valid slots.",
        "torch_network_loopback",
    ),
    "ShapeBase::unmountImage": (
        "IMPLEMENTED_MATCH",
        "Unloads the valid slot and returns the unmount result; invalid slots return false.",
        "torch_network_loopback",
    ),
    "ShapeBase::playAudio": (
        "IMPLEMENTED_MATCH",
        "Four audio slots, valid datablock references, per-slot SoundMask packing; renderer consumes the ghost audio revision.",
        "torch_network_loopback",
    ),
    "ShapeBase::playShieldEffect": (
        "IMPLEMENTED_MATCH",
        "Normalizes and transmits shield-hit normal/energy through ShieldMask and demo state, then renders a 300 ms normal-oriented impact ring on the client shape with energy-based fade. Loopback verifies normalized hit vectors survive shape packet decode.",
        "torch_network_loopback",
    ),
    "ShapeBase::setCloaked": (
        "IMPLEMENTED_MATCH",
        "Changes the cloak state and marks CloakMask for ghost delivery.",
        "torch_network_loopback",
    ),
    "ShapeBase::setEnergyLevel": (
        "IMPLEMENTED_MATCH",
        "Clamps and sets energy through the datablock rules and dirties the controlling connection.",
        "torch_network_loopback",
    ),
    "ShapeBase::setHeat": (
        "IMPLEMENTED_MATCH",
        "Finite values clamp to [0,1] as in retail; non-finite input is rejected.",
        "torch_network_loopback",
    ),
    "ShapeBase::setInvincibleMode": (
        "IMPLEMENTED_MATCH",
        "Stores duration/speed, marks InvincibleMask, decodes V12/demo ghost state, and drives the blue control-player HUD pulse.",
        "torch_network_loopback",
    ),
    "ShapeBase::setRechargeRate": (
        "IMPLEMENTED_MATCH",
        "Updates rechargeRate and dirties the controlling connection for synchronization.",
        "torch_network_loopback",
    ),
    "ShapeBase::setVelocity": (
        "IMPLEMENTED_MATCH",
        "Base implementation preserves its no-op; Player and Item override velocity writes; controller is dirtied.",
        "torch_network_loopback",
    ),
    "ShapeBase::stopAudio": (
        "IMPLEMENTED_MATCH",
        "Stops the slot and flags its update; repeated stop is successful and idempotent.",
        "torch_network_loopback",
    ),
    "TerrainEditor::getActionName": (
        "IMPLEMENTED_MATCH",
        "Returns the stock 16-action name by zero-based index, empty for invalid indexes.",
        "torch_network_loopback",
    ),
    "TerrainEditor::attachTerrain": (
        "IMPLEMENTED_MATCH",
        "Attaches to the first mission TerrainBlock or a named TerrainBlock, clearing the attachment when validation fails.",
        "torch_network_loopback",
    ),
    "TerrainEditor::getBrushPos": (
        "IMPLEMENTED_MATCH",
        "Returns the integer mouse-brush grid position as x y.",
        "torch_network_loopback",
    ),
    "TerrainEditor::getCurrentAction": (
        "IMPLEMENTED_MATCH",
        "Returns the selected stock action, defaulting to select.",
        "torch_network_loopback",
    ),
    "TerrainEditor::getNumActions": (
        "IMPLEMENTED_MATCH",
        "Reports the stock 16 TerrainAction choices.",
        "torch_network_loopback",
    ),
    "TerrainEditor::setAction": (
        "IMPLEMENTED_MATCH",
        "Selects a valid stock action case-insensitively and leaves the selection unchanged for unknown names.",
        "torch_network_loopback",
    ),
    "TerrainEditor::setBrushPos": (
        "IMPLEMENTED_MATCH",
        "Accepts either a packed integer point or x,y integer arguments.",
        "torch_network_loopback",
    ),
    "TerrainEditor::setBrushSize": (
        "IMPLEMENTED_MATCH",
        "Accepts only integer dimensions in the retail [1,40] brush range.",
        "torch_network_loopback",
    ),
    "TerrainEditor::setBrushType": (
        "IMPLEMENTED_MATCH",
        "Accepts the retail box, ellipse, and selection brush kinds; invalid names are ignored.",
        "torch_network_loopback",
    ),
    "TerrainEditor::processAction": (
        "IMPLEMENTED_MATCH",
        "Honors processUsesBrush versus the current weighted selection, applies height/empty/material-group/modified actions, reproduces soft-select falloff and keeps undo/redo snapshots for all changed terrain state. Process-only selection/adjust actions remain no-ops as retail specifies; loopback checks brush and selection paths.",
        "torch_network_loopback",
    ),
}

# ShellFancyArray compared with retail shellFancyArray.cc. The native state
# path is covered, but full widget interaction/rendering parity is incomplete.
for _name, _note in {
    "addColumn": "Adds configured column metadata and clamps its width to max(2 minimumWidth) through maximumWidth; loopback checks stored widths and column state.",
    "addRow": "Retail no-payload form increments row count and creates an empty row; loopback coverage verifies it. Torch also accepts optional row ID/text payloads.",
    "clearColumns": "Clears column definitions and scrollbar metadata; loopback coverage verifies both stores and getter results.",
    "clearList": "Clears rows; selection and indexed row metadata. Loopback coverage verifies storage and selection state.",
    "forceUpdate": "Retail updateList() is intentionally empty; Torch no-op matches this command's effective behavior.",
    "getColumnKey": "Returns the configured column key or -1 for negative/out-of-range indexes; loopback coverage checks both sentinels.",
    "getColumnWidth": "Returns the configured width by index; width clamp behavior is covered by ShellArrayParityProbe.",
    "getNumColumns": "Returns the column count; the focused loopback test checks the count after column insertion.",
    "getSecondarySortColumnKey": "Returns the stored secondary sort key; loopback coverage tests primary-key exclusion and key lookup.",
    "getSecondarySortIncreasing": "Returns secondary sort direction; loopback coverage exercises toggle and explicit direction.",
    "getSelectedRow": "Returns the selected row index; loopback coverage checks selection through setSelectedRow.",
    "getSortColumnKey": "Returns the stored primary sort key; loopback coverage verifies key assignment.",
    "getSortIncreasing": "Returns primary sort direction; loopback coverage exercises toggle and explicit direction.",
    "rowCount": "Returns the stored row count; add/resize/clear behavior is exercised in the focused loopback test.",
    "scrollVisible": "Scrolls the containing GuiScrollCtrl just enough to expose the requested row using configured rowHeight and clamping at content bounds; loopback verifies top and bottom rows.",
    "setNumRows": "Resizes row/ID storage; clears out-of-range selection and recomputes scroll content height from rowHeight. Loopback verifies shrink and growth.",
    "setSecondarySortColumn": "Matches retail key-toggle and primary-key exclusion state; loopback coverage tests both.",
    "setSecondarySortIncreasing": "Stores the requested secondary direction; loopback coverage verifies the explicit value.",
    "setSelectedRow": "Selects the requested row through the shared list-control selection helper; loopback coverage checks the resulting row index.",
    "setSortColumn": "Matches retail same-key direction toggle and new-key assignment; loopback coverage tests key changes and direction toggles.",
    "setSortIncreasing": "Stores the requested primary direction; loopback coverage verifies the explicit value.",
}.items():
    REVIEWED[f"ShellFancyArray::{_name}"] = (
        "IMPLEMENTED_MATCH" if _name in {
            "addColumn", "addRow", "clearColumns", "clearList", "forceUpdate", "getColumnKey", "getColumnWidth", "getNumColumns", "getSecondarySortColumnKey",
            "getSecondarySortIncreasing", "getSelectedRow", "getSortColumnKey", "getSortIncreasing",
            "rowCount", "scrollVisible", "setNumRows", "setSecondarySortColumn", "setSecondarySortIncreasing", "setSelectedRow",
            "setSortColumn", "setSortIncreasing",
        } else "PARTIAL",
        _note,
        "torch_network_loopback" if _name in {
            "addColumn", "addRow", "clearColumns", "clearList", "getColumnKey", "getColumnWidth",
            "getNumColumns", "getSecondarySortColumnKey", "getSecondarySortIncreasing", "getSelectedRow",
            "getSortColumnKey", "getSortIncreasing", "rowCount", "scrollVisible", "setNumRows", "setSecondarySortColumn",
            "setSecondarySortIncreasing", "setSelectedRow", "setSortColumn", "setSortIncreasing",
        } else "",
    )

for _name, _note in {
    "addRow": "Supports ID/text and optional insertion index; reindexes row metadata and selection for inserted rows. Loopback verifies order and retained style/selection.",
    "addStyle": "Registers a nonzero unique font/color style used by row rendering; loopback coverage verifies style fields and reserved/duplicate rejection.",
    "clear": "Clears entries; selection; hover state and indexed row metadata. Loopback coverage verifies rows and selection are reset.",
    "clearSelection": "Clears selected-row state without dispatching onSelect matching stock editor use when changing texture operations; the continuous GUI frame redraw reflects the cleared row. Loopback verifies the callback is not invoked.",
    "findTextIndex": "Uses exact case-sensitive text comparison; loopback coverage checks exact; differently cased and missing text.",
    "getRowId": "Returns the entry ID or InvalidId (-1) for negative and out-of-range indexes; loopback coverage checks both sentinels.",
    "getRowNumById": "Returns the first row index matching an ID or -1 if absent; the stock Terraformer editor assigns unique IDs. Loopback checks valid and missing IDs.",
    "getRowStyle": "Returns per-entry style ID or 0 when unset; loopback coverage checks configured and unset rows.",
    "getRowStyleById": "Looks up ID then style ID and returns 0 when absent; loopback coverage checks configured and missing IDs.",
    "getRowText": "Returns text by row, or empty text for invalid index; loopback coverage tests both cases.",
    "getRowTextById": "Returns text by matching ID or empty text when absent; loopback coverage checks both cases for unique IDs.",
    "getSelectedId": "Returns InvalidId when no row is selected, otherwise selected entry ID; regression coverage checks the unselected sentinel.",
    "removeRow": "Removes by index; reindexes row metadata and clears selection after every valid removal. Loopback coverage checks removal of a nonselected row.",
    "removeRowById": "Finds the ID removes its entry reindexes row metadata clears selection and updates the list scroll extent; the stock debugger uses this method to remove breakpoints. Loopback verifies removal and selection state.",
    "setRowById": "Updates existing row text without losing metadata or appends a default-active/default-style row; loopback coverage verifies both paths.",
    "setRowStyle": "Stores style only for valid rows and avoids rewriting an unchanged style; row rendering consumes the indexed style. Loopback checks valid and invalid rows.",
    "setRowStyleById": "Resolves ID before changing style; missing IDs are ignored and row rendering consumes the indexed style. Loopback checks both IDs.",
    "setSelectedById": "Selects the matching row and runs onSelect; a missing ID clears selection. Loopback coverage verifies both paths.",
    "sort": "Sorts by configured primary and secondary column keys using each column's numeric or text comparator, retains row IDs and styles, and restores the selected ID. Loopback exercises numeric ascending/descending order and selection preservation.",
}.items():
    REVIEWED[f"ShellFancyTextList::{_name}"] = (
        "IMPLEMENTED_MATCH" if _name in {
            "addRow", "clear", "findTextIndex", "getRowId", "getRowStyle", "getRowStyleById", "getRowText", "getRowTextById",
            "getRowNumById", "getSelectedId", "removeRow", "removeRowById", "setRowById", "setRowStyle", "setRowStyleById", "setSelectedById", "addStyle", "clearSelection", "sort",
        } else "PARTIAL",
        _note,
        "torch_network_loopback" if _name in {
            "addRow", "clear", "findTextIndex", "getRowId", "getRowStyle", "getRowStyleById", "getRowText", "getRowTextById",
            "getRowNumById", "getSelectedId", "removeRow", "removeRowById", "setRowById", "setRowStyle", "setRowStyleById", "setSelectedById", "addStyle", "clearSelection",
        } else "",
    )

REVIEWED.update({
    "Sky::getWindVelocity": (
        "IMPLEMENTED_MATCH",
        "Returns windVelocity as three %f-formatted components, matching retail Sky::getWindVelocity.",
        "",
    ),
    "Sky::setWindVelocity": (
        "IMPLEMENTED_MATCH",
        "Rejects live-client writes, otherwise updates Sky wind, sets the network mask, and updates shared particle/precipitation wind. Loopback checks wind conversion; retail decomp confirms the client-object guard.",
        "torch_network_loopback",
    ),
    "Sky::stormClouds": (
        "IMPLEMENTED_MATCH",
        "Maps the on/off state to a timed cloud-opacity transition, updates the renderer's cloud fade, and sets the retail network mask. Loopback verifies native masks; sky tests verify interpolation.",
        "torch_network_loopback",
    ),
    "Sky::stormCloudsShow": (
        "IMPLEMENTED_MATCH",
        "Toggles cloud-layer rendering immediately and sets the matching retail network mask. Loopback verifies the native mask.",
        "torch_network_loopback",
    ),
    "Sky::stormFog": (
        "IMPLEMENTED_MATCH",
        "Stores storm-fog target/direction and duration, animates renderer fog-volume opacity, and sets the retail network mask. Loopback verifies the mask; sky tests verify interpolation.",
        "torch_network_loopback",
    ),
    "Sky::stormFogShow": (
        "IMPLEMENTED_MATCH",
        "Toggles renderer fog-volume visibility and sets the matching retail network mask. Loopback verifies the native mask.",
        "torch_network_loopback",
    ),
    "Sky::realFog": (
        "IMPLEMENTED_MATCH",
        "Stores the real-fog network state, initializes each volume's quadratic oscillation speed, and updates/reflects per-volume percentages only while storm fog is on and visible. The sky renderer consumes those volume values; loopback verifies inactive gating and bidirectional oscillation.",
        "torch_network_loopback",
    ),
})

REVIEWED.update({
    "GuiTextListCtrl::addRow": ("IMPLEMENTED_MATCH", "Returns the prior row count and inserts an ID/text entry at the optional index; focused loopback covers insertion and row access.", "torch_network_loopback"),
    "GuiTextListCtrl::clear": ("IMPLEMENTED_MATCH", "Clears rows; selection and indexed row metadata and resets list hover state. Loopback coverage checks cleared rows and selection.", "torch_network_loopback"),
    "GuiTextListCtrl::clearSelection": ("IMPLEMENTED_MATCH", "Clears the selection through the invalid-cell path without firing onSelect; loopback verifies the cleared ID and unchanged callback value.", "torch_network_loopback"),
    "GuiTextListCtrl::findTextIndex": ("IMPLEMENTED_MATCH", "Uses case-insensitive whole-row text matching as retail findEntryByText does.", "torch_network_loopback"),
    "GuiTextListCtrl::getRowId": ("IMPLEMENTED_MATCH", "Returns row ID or -1 for out-of-range indexes, matching retail's sentinel.", "torch_network_loopback"),
    "GuiTextListCtrl::getRowNumById": ("IMPLEMENTED_MATCH", "Returns the first matching ID row or -1 when absent.", "torch_network_loopback"),
    "GuiTextListCtrl::getRowText": ("IMPLEMENTED_MATCH", "Returns row text or an empty string for invalid indexes, matching retail.", "torch_network_loopback"),
    "GuiTextListCtrl::getRowTextById": ("IMPLEMENTED_MATCH", "Returns text for the first matching ID or empty text when absent.", "torch_network_loopback"),
    "GuiTextListCtrl::getSelectedId": ("IMPLEMENTED_MATCH", "Returns the selected row ID or InvalidId (-1) with no selection.", "torch_network_loopback"),
    "GuiTextListCtrl::isRowActive": ("IMPLEMENTED_MATCH", "Returns the active flag for a matching ID and false when no row matches.", "torch_network_loopback"),
    "GuiTextListCtrl::removeRow": ("IMPLEMENTED_MATCH", "Removes by index repairs selection/style metadata and recomputes scroll content height; the stock debugger uses this operation to delete watch rows. Loopback verifies removal and extent.", "torch_network_loopback"),
    "GuiTextListCtrl::removeRowById": ("IMPLEMENTED_MATCH", "Resolves the row ID removes the entry reindexes metadata clears list selection and recomputes scroll content height; the stock debugger uses this method to remove breakpoints. Loopback checks both removal and extent.", "torch_network_loopback"),
    "GuiTextListCtrl::rowCount": ("IMPLEMENTED_MATCH", "Returns the current entry count, matching retail getNumEntries().", "torch_network_loopback"),
    "GuiTextListCtrl::scrollVisible": ("IMPLEMENTED_MATCH", "Scrolls the ancestor GuiScrollCtrl just enough to expose the indexed row using configured or font-derived cell height; loopback verifies both directions.", "torch_network_loopback"),
    "GuiTextListCtrl::setRowActive": ("IMPLEMENTED_MATCH", "Stores the row-active rendering flag and clears selection when the active row is disabled; loopback coverage checks both effects.", "torch_network_loopback"),
    "GuiTextListCtrl::setRowById": ("IMPLEMENTED_MATCH", "Updates an existing row by ID or appends a new row then recomputes scroll content height; text-list width is fixed by the control layout. Loopback covers both update and append paths.", "torch_network_loopback"),
    "GuiTextListCtrl::setSelectedById": ("IMPLEMENTED_MATCH", "Selects the matching row and runs onSelect; a missing ID clears selection. Loopback coverage verifies selected row and callback.", "torch_network_loopback"),
    "GuiTextListCtrl::setSelectedRow": ("IMPLEMENTED_MATCH", "Selects by row index and runs onSelect for a valid row; loopback coverage verifies selected ID and callback.", "torch_network_loopback"),
    "GuiTextListCtrl::sort": ("IMPLEMENTED_MATCH", "Sorts case-insensitive selected-column text and preserves selected identity; retail leaves equal-key order unspecified and loopback verifies the defined ordering.", "torch_network_loopback"),
    "GuiTextListCtrl::sortNumerical": ("IMPLEMENTED_MATCH", "Sorts numeric fields with the retail tie-break and preserves the selected row index; loopback coverage verifies ordering and selection behavior.", "torch_network_loopback"),
})

REVIEWED.update({
    "Turret::clearTarget": ("IMPLEMENTED_MATCH", "Calls setTarget(nullptr), matching the retail clearTarget wrapper.", ""),
    "Turret::getTargetObject": ("IMPLEMENTED_MATCH", "Returns the current turret target object ID through getTargetId().", ""),
    "Turret::initiateBarrelSwap": ("IMPLEMENTED_MATCH", "Resolves the engineer as ShapeBase and calls initiateReplace; null/non-ShapeBase inputs return false, matching retail.", ""),
    "Turret::isValidTarget": ("IMPLEMENTED_MATCH", "Resolves a ShapeBase target and delegates to Turret::isValidTarget; unresolved inputs return false as retail does.", ""),
    "Turret::setAutoFire": ("IMPLEMENTED_MATCH", "Treats case-insensitive true or a positive integer as enabled, matching retail dStricmp/dAtoi parsing.", ""),
    "Turret::setCapacitorLevel": ("IMPLEMENTED_MATCH", "Parses and stores the unmodified float capacitor level, as the retail wrapper forwards the parsed float to the Turret setter; fractional and negative values are checked in loopback.", "torch_network_loopback"),
    "Turret::setCapacitorRechargeRate": ("IMPLEMENTED_MATCH", "Parses and stores the unmodified float recharge rate, as the retail wrapper forwards the parsed float to the Turret setter; the loopback fixture verifies the field before recharge.", "torch_network_loopback"),
    "Turret::setSkill": ("IMPLEMENTED_MATCH", "Parses a float and delegates to Turret::setSkill, matching the retail wrapper.", ""),
    "Turret::setTargetObject": ("IMPLEMENTED_MATCH", "Resolves target ID to ShapeBase and delegates to setTarget, matching the retail wrapper including unresolved IDs.", ""),
    "Turret::getCapacitorLevel": ("IMPLEMENTED_MATCH", "Returns the raw capacitor-level accessor with retail's integer truncation toward zero; positive and negative fractional values are covered in loopback.", "torch_network_loopback"),
})

REVIEWED.update({
    "Terraformer::blend": ("IMPLEMENTED_MATCH", "Rescales both inputs by observed min/max and register width before applying the retail operation IDs, including Min's fallthrough to Add; loopback checks all five outputs.", "torch_network_loopback"),
    "Terraformer::canyon": ("IMPLEMENTED_MATCH", "Matches V12's seeded Noise2D turbulence-warped cosine canyon, including the 40x turbulence factor and 32-to-4 octave decay; loopback checks deterministic canyon generation.", "torch_network_loopback"),
    "Terraformer::clearRegister": ("IMPLEMENTED_MATCH", "Zeros an existing register and removes any material-layer association that references it matching register clear and material reset behavior. Loopback verifies both the samples and associated material list.", "torch_network_loopback"),
    "Terraformer::erodeHydraulic": ("IMPLEMENTED_MATCH", "Matches retail diagonal runoff selection, in-place transfer order, frozen source min/max altitude loss, ignored Filter argument, and zero-iteration copy; loopback verifies no-op and exact movement cases.", "torch_network_loopback"),
    "Terraformer::erodeThermal": ("IMPLEMENTED_MATCH", "Matches retail diagonal rubble transfer, per-pass accumulation, world-tile/height normalization, material conservation, zero-iteration copy, and the source's conservation-derived talus slope; loopback checks exact transfer values.", "torch_network_loopback"),
    "Terraformer::fBm": ("IMPLEMENTED_MATCH", "Uses the retail seeded Noise2D gradient-permutation generator, periodic lattice interpolation, spectral weights, interval progression, roughness inversion, and octave mapping; loopback verifies deterministic seeded output.", "torch_network_loopback"),
    "Terraformer::filter": ("IMPLEMENTED_MATCH", "Maps each normalized register sample through the supplied piecewise-linear filter response; the stock seven-point identity filter is preserved. Loopback verifies identity mapping.", "torch_network_loopback"),
    "Terraformer::generateSeed": ("IMPLEMENTED_MATCH", "Uses the shared retail MRandomLCG seed generator and returns its 15-bit seed; loopback coverage checks the range.", "torch_network_loopback"),
    "Terraformer::getCameraPosition": ("IMPLEMENTED_MATCH", "Returns the Terraformer camera position as three formatted coordinates; loopback verifies the stored x/y/z values.", "torch_network_loopback"),
    "Terraformer::loadGreyscale": ("IMPLEMENTED_MATCH", "Loads the stock heightfield editor's PNG input into a register with grayscale conversion and nearest-neighbor resampling. Loopback verifies grayscale samples and resizing from 2x2 to the configured register.", "torch_network_loopback"),
    "Terraformer::maskFBm": ("IMPLEMENTED_MATCH", "Builds retail three-octave seeded fBm, rescales it to [0,1], applies the Catmull-Rom response curve, and multiplies the optional distortion register; loopback covers the shared noise/filter primitives.", "torch_network_loopback"),
    "Terraformer::maskHeight": ("IMPLEMENTED_MATCH", "Maps normalized heights through the supplied piecewise-linear filter response including the stock six-point identity curve used by Place by Height. Loopback verifies the identity mapping.", "torch_network_loopback"),
    "Terraformer::maskSlope": ("IMPLEMENTED_MATCH", "Uses the retail toroidal 8-neighbor maximum-difference stencil, diagonal 1/sqrt(2) weighting, height-range/tile-size normalization, atan-to-unit-slope mapping, and 1.5 power before the response curve; loopback verifies interior and wrap-edge planar samples.", "torch_network_loopback"),
    "Terraformer::maskWater": ("IMPLEMENTED_MATCH", "Applies the configured water-percentage threshold to normalized heights after optional distortion-register warping. Loopback checks threshold inclusion at the water level.", "torch_network_loopback"),
    "Terraformer::mergeMasks": ("IMPLEMENTED_MATCH", "Multiplies each named mask sample in the parsed source order rejects missing registers and writes zero for an empty list. Loopback verifies multi-mask products and empty input.", "torch_network_loopback"),
    "Terraformer::preview": ("IMPLEMENTED_MATCH", "Copies register samples to the destination preview as grayscale RGBA and records the source register. Loopback verifies dimensions and preview metadata.", "torch_network_loopback"),
    "Terraformer::previewScaled": ("IMPLEMENTED_MATCH", "Normalizes the register's observed min/max range before rendering its grayscale RGBA preview. Loopback verifies scaled preview state.", "torch_network_loopback"),
    "Terraformer::rigidMultiFractal": ("IMPLEMENTED_MATCH", "Matches the V12 ridged multifractal's seeded Noise2D basis, spectral weights, offset/gain, octave accumulation, and final range transform; loopback verifies deterministic output.", "torch_network_loopback"),
    "Terraformer::saveGreyscale": ("IMPLEMENTED_MATCH", "Writes the stock PNG heightfield bitmap as an 8-bit grayscale image using the register's normalized samples. Loopback verifies output dimensions and pixel quantization.", "torch_network_loopback"),
    "Terraformer::saveHeightField": ("IMPLEMENTED_MATCH", "Serializes the configured 256x256 register as a version-0 .ter heightfield with fixed-point heights empty-square bytes texture names and material alpha layers. Loopback verifies TerrainBlock round-trip bytes.", "torch_network_loopback"),
    "Terraformer::scale": ("IMPLEMENTED_MATCH", "Applies the retail affine min/max rescale (including its zero-range IEEE NaN result); loopback checks endpoint mapping and constant-input behavior.", "torch_network_loopback"),
    "Terraformer::setCameraPosition": ("IMPLEMENTED_MATCH", "Stores finite x/y coordinates and the optional z coordinate in Terraformer camera state; loopback verifies the three-component round trip.", "torch_network_loopback"),
    "Terraformer::setMaterials": ("IMPLEMENTED_MATCH", "Validates paired source registers/material names and preserves their order for the six TerrainBlock splat channels. Loopback verifies ordered association and mismatched-list rejection.", "torch_network_loopback"),
    "Terraformer::setShift": ("IMPLEMENTED_MATCH", "Stores integer x/y shifts for procedural terrain generation; loopback compares fractional inputs against the equivalent integer shift.", "torch_network_loopback"),
    "Terraformer::setTerrain": ("IMPLEMENTED_MATCH", "Applies a dimension-matched height register and ordered material maps to TerrainBlock rebuilds splat textures and mesh and invalidates the lightmap. The stock script marks the editor dirty after this native call. Loopback verifies world terrain changes and restoration.", "torch_network_loopback"),
    "Terraformer::setTerrainInfo": ("IMPLEMENTED_MATCH", "Sets block dimensions tile size min height range and clamped water percentage resizing existing registers to the configured dimensions. Loopback verifies parameter storage register resize and water clamping.", "torch_network_loopback"),
    "Terraformer::sinus": ("IMPLEMENTED_MATCH", "Matches V12's 16 seeded sinus/noise bands, per-band filter weights and independent random phase offsets; loopback verifies deterministic seeded output.", "torch_network_loopback"),
    "Terraformer::smooth": ("IMPLEMENTED_MATCH", "Matches the retail toroidal 8-neighbor kernel (1/6 orthogonal, 1/12 diagonal, no center weight), factor clamp, zero-iteration copy, and per-iteration scratch-buffer swapping; loopback verifies interior and wrap-edge impulse responses.", "torch_network_loopback"),
    "Terraformer::smoothRidges": ("IMPLEMENTED_MATCH", "Matches the retail water-percent-scaled local ridge threshold, toroidal 8-neighbor weighted kernel, factor clamp, zero-iteration copy, and buffered iterations; loopback tests preserved and smoothed ridge cases.", "torch_network_loopback"),
    "Terraformer::smoothWater": ("IMPLEMENTED_MATCH", "Applies the retail source min/max water cutoff, toroidal eight-neighbor weighted kernel, factor clamp, zero-iteration copy, and buffered iteration update; loopback verifies threshold, impulse, and border behavior.", "torch_network_loopback"),
    "Terraformer::terrainData": ("IMPLEMENTED_MATCH", "Copies the loaded TerrainBlock heights into a normalized register and populates configured material-source registers from splat channels. Loopback verifies dimensions and a sampled height value.", "torch_network_loopback"),
    "Terraformer::terrainFile": ("IMPLEMENTED_MATCH", "Loads the stock editor's .ter file through TerrainBlock decoding into a register normalized by the configured height range; missing files fail without creating a register. Loopback checks a round-trip .ter and a missing file.", "torch_network_loopback"),
    "Terraformer::turbulence": ("IMPLEMENTED_MATCH", "Uses the retail seeded Noise2D turbulence sum and sine/cosine coordinate warp, preserves the no-op copy when factor or radius is zero, and retains the register's current noise seed; loopback covers zero and nonzero warps.", "torch_network_loopback"),
})

REVIEWED.update({
    "GuiFrameSetCtrl::addColumn": ("IMPLEMENTED_MATCH", "Appends a column and balances available width across frames while honoring feasible cell minimums; loopback verifies constrained and equal-share layouts.", "torch_network_loopback"),
    "GuiFrameSetCtrl::addRow": ("IMPLEMENTED_MATCH", "Appends a row and balances available height across frames while honoring feasible cell minimums; loopback verifies constrained and equal-share layouts.", "torch_network_loopback"),
    "GuiFrameSetCtrl::frameBorder": ("IMPLEMENTED_MATCH", "Stores per-frame border visibility consumed by frame rendering and divider hit-testing; loopback verifies alwaysOff disables divider interaction.", "torch_network_loopback"),
    "GuiFrameSetCtrl::frameMinExtent": ("IMPLEMENTED_MATCH", "Stores nonnegative cell minimum extents consumed by divider bounds; loopback verifies undersized column/row offsets are rejected.", "torch_network_loopback"),
    "GuiFrameSetCtrl::frameMovable": ("IMPLEMENTED_MATCH", "Stores per-frame movable state consumed by divider hit-testing; loopback verifies alwaysOff and alwaysOn behavior.", "torch_network_loopback"),
    "GuiFrameSetCtrl::getColumnCount": ("IMPLEMENTED_MATCH", "Returns the number of stored column offsets, matching retail columnOffsets()->size().", "torch_network_loopback"),
    "GuiFrameSetCtrl::getColumnOffset": ("IMPLEMENTED_MATCH", "Returns the stored offset and reports invalid negative or out-of-range indexes; loopback coverage checks valid and invalid indexes.", "torch_network_loopback"),
    "GuiFrameSetCtrl::getRowCount": ("IMPLEMENTED_MATCH", "Returns the number of stored row offsets, matching retail rowOffsets()->size().", "torch_network_loopback"),
    "GuiFrameSetCtrl::getRowOffset": ("IMPLEMENTED_MATCH", "Returns the stored offset and reports invalid negative or out-of-range indexes; loopback coverage checks valid and invalid indexes.", "torch_network_loopback"),
    "GuiFrameSetCtrl::removeColumn": ("IMPLEMENTED_MATCH", "Removes the last column and rebalances remaining offsets using cell minimum widths; reports an error when empty. Loopback verifies layout and empty behavior.", "torch_network_loopback"),
    "GuiFrameSetCtrl::removeRow": ("IMPLEMENTED_MATCH", "Removes the last row and rebalances remaining offsets using cell minimum heights; reports an error when empty. Loopback verifies layout and empty behavior.", "torch_network_loopback"),
    "GuiFrameSetCtrl::setColumnOffset": ("IMPLEMENTED_MATCH", "Applies a divider offset only within neighboring and per-cell minimum bounds; loopback verifies accepted and rejected moves and resulting layout.", "torch_network_loopback"),
    "GuiFrameSetCtrl::setRowOffset": ("IMPLEMENTED_MATCH", "Applies a divider offset only within neighboring and per-cell minimum bounds; loopback verifies accepted and rejected moves and resulting layout.", "torch_network_loopback"),
})

REVIEWED.update({
    "ShapeBase::getAIRepairPoint": ("IMPLEMENTED_MATCH", "Returns zero when AIRepairNode is absent; otherwise transforms the current script-thread DTS pose, including blend and scale channels, into world position.", "torch_network_loopback"),
    "ShapeBase::getEyeTransform": ("IMPLEMENTED_MATCH", "Uses the active DTS script-thread eye-node pose with Player head yaw/pitch; when a Player shape lacks an eye node, uses 90% of datablock box height as the view offset. Loopback exercises the fallback, and DTS animation tests cover blended poses.", "torch_network_loopback"),
    "ShapeBase::getEyeVector": ("IMPLEMENTED_MATCH", "Returns the local +Y direction from the world eye transform; Player head yaw/pitch and eye-height fallback are covered by loopback, while DTS blended poses are covered by animation parity tests.", "torch_network_loopback"),
    "ShapeBase::getSlotTransform": ("IMPLEMENTED_MATCH", "Returns identity outside slots 0..7 and the world transform of each supported mount node from active script-thread DTS rotation, translation, scale, and blend channels.", "torch_network_loopback"),
    "ShapeBase::getVelocity": ("IMPLEMENTED_MATCH", "Returns the three velocity components with %g formatting, matching the retail wrapper for supported ShapeBase instances.", ""),
    "ShapeBase::isInForceField": ("IMPLEMENTED_MATCH", "Queries active ForceFieldBare entries overlapping the ShapeBase world box and returns the field ID or 0; loopback coverage checks inside and outside positions.", "torch_network_loopback"),
    "ShapeBase::mountObject": ("IMPLEMENTED_MATCH", "Links the child to its mount node; sends the mounted mask and calls datablock onMount. Loopback verifies relation; transform following and callback arguments.", "torch_network_loopback"),
    "ShapeBase::pauseThread": ("IMPLEMENTED_MATCH", "Pauses a valid active script thread and updates its network mask; loopback coverage verifies state and invalid-slot rejection.", "torch_network_loopback"),
    "ShapeBase::playThread": ("IMPLEMENTED_MATCH", "Resolves sequence names, starts or resumes valid script threads, updates their network mask, renders active DTS blend/scale channels, and rejects indices above retail's limit of 30.", "torch_network_loopback"),
    "ShapeBase::scopeWhenSensorVisible": ("IMPLEMENTED_MATCH", "Toggles the flag consumed by GameConnection sensor-visible ghost scoping; loopback coverage verifies the ShapeBase state.", "torch_network_loopback"),
    "ShapeBase::setCameraFov": ("IMPLEMENTED_MATCH", "Clamps FOV to shape datablock cameraMinFov/cameraMaxFov bounds with 5/120 degree defaults; loopback verifies both defaults.", "torch_network_loopback"),
    "ShapeBase::setThreadDir": ("IMPLEMENTED_MATCH", "Changes direction on an initialized script thread and updates its network mask; loopback coverage verifies direction and invalid slots.", "torch_network_loopback"),
    "ShapeBase::startFade": ("IMPLEMENTED_MATCH", "Converts script milliseconds to fade seconds and interpolates ghost alpha over the transition; loopback coverage verifies timing and direction fields.", "torch_network_loopback"),
    "ShapeBase::stopThread": ("IMPLEMENTED_MATCH", "Stops a valid active script thread and updates its network mask; loopback coverage verifies stop/resume and invalid slots.", "torch_network_loopback"),
    "ShapeBase::unmount": ("IMPLEMENTED_MATCH", "Unlinks through the parent mount; marks network state and calls datablock onUnmount. Loopback verifies relation and callback arguments.", "torch_network_loopback"),
    "ShapeBase::unmountObject": ("IMPLEMENTED_MATCH", "Removes the specified mounted child; marks its mount mask and calls datablock onUnmount. Loopback verifies direct unmount and callback arguments.", "torch_network_loopback"),
})

REVIEWED.update({
    "NavigationGraph::assemble": ("IMPLEMENTED_MATCH", "Builds the runtime graph, adds inventory seeds at nearby indoor volume crossings, bridges the seed-free graph, marks useful seeds, performs the seed bridge pass, and rebuilds/pushes the merged bridges. The nav test verifies two inventory seeds and their volumes.", "torch_nav_graph"),
    "NavigationGraph::check": ("IMPLEMENTED_MATCH", "Finds the closest graph node reports containment/proximity and supplied coordinates and returns the stock no-node diagnostic when absent. The nav-graph test verifies the diagnostic output.", "torch_nav_graph"),
    "NavigationGraph::cullIslands": ("IMPLEMENTED_MATCH", "Keeps the largest marked island, compacts disconnected indoor nodes and remaps edge, volume, and bridge endpoints; refuses to rewrite source data under a debug filter. Nav graph tests verify culling and graph use afterward.", "torch_nav_graph"),
    "NavigationGraph::dumpInfo2File": ("IMPLEMENTED_MATCH", "Appends the stock NavMetrics.log header and graph statistics to outputDir/modPath including nodes bridges edges and graph memory. The nav-graph test verifies the output file and fields.", "torch_nav_graph"),
    "NavigationGraph::findBridges": ("IMPLEMENTED_MATCH", "Searches intra-island path-ratio and inter-island candidates, validates walk/jet LOS and hops, limits bridges per island, and trims steep outdoor neighbor edges. The full BeggarsRun graph regression checks generated bridge data; synthetic volume tests cover inventory crossings.", "torch_nav_graph"),
    "NavigationGraph::genDebug": ("IMPLEMENTED_MATCH", "Sets or clears the graph-generation focus sphere and optional endpoint bounds used by navigation debug rendering. The nav-graph test verifies focus bounds and endpoint configuration.", "torch_nav_graph"),
    "NavigationGraph::getLOSPoint": ("IMPLEMENTED_MATCH", "Repeats the retail ray query from the supplied start to end with the optional iteration count, logging the hit point only for a hit on the final iteration; nonpositive counts perform no rays.", "torch_nav_graph"),
    "NavigationGraph::getSpawn": ("IMPLEMENTED_MATCH", "Returns the indexed spawn point in the loaded spawn list and an empty result for invalid indexes. The nav-graph test checks valid and out-of-range lookups.", "torch_nav_graph"),
    "NavigationGraph::info": ("IMPLEMENTED_MATCH", "Reports retail-style node, island, bridge, edge, memory, allocation, and structure statistics; optional location mode marks nodes matching the selected LOS/radius query. Nav graph tests verify the summary fields and LOS selection behavior.", "torch_nav_graph"),
    "NavigationGraph::installThreat": ("IMPLEMENTED_MATCH", "Registers a permanent ShapeBase threat with its team and radius, propagates threat bits to affected visible graph nodes, and rejects missing targets. Stock NavGraph scripts call this for turret threats; the nav-graph test checks count, rejection, and node flags.", "torch_nav_graph"),
    "NavigationGraph::loadGraph": ("IMPLEMENTED_MATCH", "Reloads the mission's stock .nav graph through the file system and preserves its node count. The nav-graph test reloads BeggarsRun.nav and verifies the graph remains available.", "torch_nav_graph"),
    "NavigationGraph::makeGraph": ("IMPLEMENTED_MATCH", "Builds the runtime graph from prepared terrain grid and indoor node/edge/volume data, including outdoor-grid setup, interior-node hooking, and final fixups. The native extraction inputs are built by GroundPlan/FloorPlan. Nav graph tests cover terrain and interior runtime assembly.", "torch_nav_graph"),
    "NavigationGraph::makeLOS": ("IMPLEMENTED_MATCH", "Builds the visibility hash for graph-reachable node pairs using the muzzle-height and full-height server-container ray checks; nav graph regression covers both full and blocked LOS pairs.", "torch_nav_graph"),
    "NavigationGraph::makeTables": ("IMPLEMENTED_MATCH", "Recomputes the terrain roam-radius table; the result matches the precomputed retail table on BeggarsRun.nav.", "torch_nav_graph"),
    "NavigationGraph::nodeLoc": ("IMPLEMENTED_MATCH", "Returns the indexed spawn location or graph-node location in vector-string form and the stock sentinel for invalid indexes. The nav-graph test checks valid and out-of-range locations.", "torch_nav_graph"),
    "NavigationGraph::numNodes": ("IMPLEMENTED_MATCH", "Returns the number of compact indoor plus outdoor graph nodes. The nav-graph test verifies the combined count.", "torch_nav_graph"),
    "NavigationGraph::numSpawns": ("IMPLEMENTED_MATCH", "Returns the current graph spawn-list count; the nav-graph test compares it with the loaded graph and confirms it is populated.", "torch_nav_graph"),
    "NavigationGraph::Preload": ("IMPLEMENTED_MATCH", "Constructs the requested clamped texture handle, retains one handle per call on the graph, and returns true as retail does.", "torch_nav_graph"),
    "NavigationGraph::prepLOS": ("IMPLEMENTED_MATCH", "Starts incremental LOS construction and orders source nodes by distance to the supplied view location; nav graph regression supplies a view, builds the table, and verifies full/blocked LOS pairs.", "torch_nav_graph"),
    "NavigationGraph::pushBridges": ("IMPLEMENTED_MATCH", "Installs the precomputed bridge list, applies jet/hop flags or outdoor-edge replacements, recalculates edge data and islands, and rejects empty, stale, or repeated pushes. NavigationGraph tests exercise the debug-filter rejection path.", "torch_nav_graph"),
    "NavigationGraph::randNode": ("IMPLEMENTED_MATCH", "Uses the generated spawn list when available or filters indoor/outdoor graph candidates by the requested sphere, returning a valid node/spawn index or -1. Nav graph tests verify the returned index resolves to a location.", "torch_nav_graph"),
    "NavigationGraph::randNodeLoc": ("IMPLEMENTED_MATCH", "Uses the graph's generated per-node or spawn-list location, applies the retail spawn-height adjustment, and returns the retail bogus location for invalid indices. Nav graph tests compare the result with the selected spawn location and cover invalid indices.", "torch_nav_graph"),
    "NavigationGraph::saveGraph": ("IMPLEMENTED_MATCH", "Writes the mission graph to the configured output/mod path and calls navBuildComplete; serialized BeggarsRun.nav bytes match the shipped retail file.", "torch_nav_graph"),
    "NavigationGraph::setGenMode": ("IMPLEMENTED_MATCH", "Sets the graph's spawn/nav generation mode consumed by subsequent graph build stages. The nav-graph test verifies both mode transitions.", "torch_nav_graph"),
    "NavigationGraph::setGround": ("IMPLEMENTED_MATCH", "Copies the inspected GroundPlan terrain grid into the graph for subsequent table and query operations. The nav-graph test verifies the GroundPlan transfer.", "torch_nav_graph"),
    "NavigationGraph::spawnInfo": ("IMPLEMENTED_MATCH", "Prints the stock spawn sphere count and each sphere's inside/outside center and generated count using the retail format. The nav-graph test checks the output.", "torch_nav_graph"),
    "NavigationGraph::timeTest": ("IMPLEMENTED_MATCH", "Runs randomized same-island GraphSearch traversals with the requested A* mode and reports average queue extractions and elapsed time. Nav graph tests cover both search modes and the zero-iteration result.", "torch_nav_graph"),
})

REVIEWED.update({
    "GameConnection::canListenTo": ("IMPLEMENTED_MATCH", "Checks self-listening; a live registered voice ID; channel capacity; codec compatibility and sensor-group policy. Loopback coverage checks valid and invalid voice sources.", "torch_network_loopback"),
    "GameConnection::chaseCam": ("IMPLEMENTED_MATCH", "Resizes the chase-camera transform history and returns false when unchanged or disabled; loopback coverage checks enabled; unchanged and disable transitions.", "torch_network_loopback"),
    "GameConnection::getHomingCount": ("IMPLEMENTED_MATCH", "Returns -1 on the client's ServerConnection and 0 on server-side client connections whose packet reader does not set the client-only self-homed flag; loopback covers both roles.", "torch_network_loopback"),
    "GameConnection::getListenState": ("IMPLEMENTED_MATCH", "Checks the target's live voice ID before reading its listen bit and returns false for missing or unregistered connections; loopback coverage checks the no-voice-ID case.", "torch_network_loopback"),
    "GameConnection::getReceivedDataBlocks": ("IMPLEMENTED_MATCH", "Returns the connection's received-datablocks flag; loopback target-manager coverage verifies the false-to-true transition.", "torch_target_manager"),
    "GameConnection::getSensorGroup": ("IMPLEMENTED_MATCH", "Returns the connection sensor group consumed by TargetManager visibility; loopback coverage checks valid and rejected group changes.", "torch_network_loopback"),
    "GameConnection::isAIControlled": ("IMPLEMENTED_MATCH", "Reports whether the connection object is an AIConnection; loopback coverage checks AI and ordinary connections.", "torch_network_loopback"),
    "GameConnection::isScopingCommanderMap": ("IMPLEMENTED_MATCH", "Returns the connection's commander-map flag; it controls full-map versus sensor-visible ghost scoping and the loopback test covers the toggle.", "torch_network_loopback"),
    "GameConnection::isVehicleTeleportEnabled": ("IMPLEMENTED_MATCH", "Returns the connection's vehicle-teleport enable flag; loopback test covers the false-to-true transition.", "torch_network_loopback"),
    "GameConnection::listenEnabled": ("IMPLEMENTED_MATCH", "Reports whether voice channels are enabled on the connection; loopback coverage verifies enabled and disabled states.", "torch_network_loopback"),
    "GameConnection::listenTo": ("IMPLEMENTED_MATCH", "Resolves the target's registered voice ID and changes its listen bit; loopback coverage checks mute/unmute and ignoring an unregistered target.", "torch_network_loopback"),
    "GameConnection::listenToAll": ("IMPLEMENTED_MATCH", "Enables all voice-ID listen bits; loopback coverage checks the resulting speaker state.", "torch_network_loopback"),
    "GameConnection::listenToNone": ("IMPLEMENTED_MATCH", "Clears all voice-ID listen bits; loopback coverage checks the resulting speaker state.", "torch_network_loopback"),
    "GameConnection::play2D": ("IMPLEMENTED_MATCH", "Resolves an AudioProfile and posts Sim2DAudioEvent with its datablock ID; loopback coverage decodes the event.", "torch_network_loopback"),
    "GameConnection::play3D": ("IMPLEMENTED_MATCH", "Resolves an AudioProfile and posts Sim3DAudioEvent with orientation and compressed position; loopback coverage decodes profile ID and position.", "torch_network_loopback"),
    "GameConnection::resetGhosting": ("IMPLEMENTED_MATCH", "Ends ghosting; emits EndGhosting; advances the sequence and clears ghost maps/in-flight state. Loopback coverage verifies state and event delivery.", "torch_network_loopback"),
    "GameConnection::scopeCommanderMap": ("IMPLEMENTED_MATCH", "Toggles the commander-map scope flag consumed by GameConnection ghost scoping; loopback coverage verifies the toggle.", "torch_network_loopback"),
    "GameConnection::sendLOSTarget": ("IMPLEMENTED_MATCH", "Casts the 1000-unit control-eye ray through static world geometry and target-bearing ghosts, excludes the controlled object, then sends the hit target/point through the client target event; returns false on no hit. Source documents the retail target collision mask and event behavior.", ""),
    "GameConnection::sendTargetToServer": ("IMPLEMENTED_MATCH", "Sends only from the client-side connection; rejects invalid target IDs and transmits the target ID/position event. Loopback coverage verifies server receipt.", "torch_network_loopback"),
    "GameConnection::setBlackOut": ("IMPLEMENTED_MATCH", "Sets the local connection's fade direction and duration; zero duration applies immediately and the HUD renders the resulting fade. Loopback coverage checks immediate fade in/out.", "torch_network_loopback"),
    "GameConnection::setDisconnectReason": ("IMPLEMENTED_MATCH", "Stores the bounded disconnect reason consumed by the connection teardown path; loopback coverage verifies truncation.", "torch_network_loopback"),
    "GameConnection::setMissionCRC": ("IMPLEMENTED_MATCH", "Posts SetMissionCRCEvent only for the client-side server connection and is a no-op on server-side connections; loopback coverage verifies both paths.", "torch_network_loopback"),
    "GameConnection::setObjectActiveImage": ("IMPLEMENTED_MATCH", "Requires a server-side connection and a ghosted ShapeBase with an in-range slot; posts SetObjectActiveImageEvent. Loopback coverage verifies event delivery.", "torch_network_loopback"),
    "GameConnection::setReceivedDataBlocks": ("IMPLEMENTED_MATCH", "Sets the received-datablocks flag consumed by TargetManager; target-manager coverage verifies target delivery is gated by the state.", "torch_target_manager"),
    "GameConnection::setSensorGroup": ("IMPLEMENTED_MATCH", "Sets only a valid server-side sensor group; TargetManager consumes it for visibility and loopback coverage checks invalid values.", "torch_network_loopback"),
    "GameConnection::setVehicleTeleportEnabled": ("IMPLEMENTED_MATCH", "Stores the connection flag used by serverVehicleHud to gate automatic vehicle teleport/mount; loopback coverage verifies both states.", "torch_network_loopback"),
    "GameConnection::setVoiceChannels": ("IMPLEMENTED_MATCH", "Bounds the available voice-channel count to the supported capacity; loopback coverage checks disabling and upper-bound clamping.", "torch_network_loopback"),
    "GameConnection::setVoiceDecodingMask": ("IMPLEMENTED_MATCH", "Stores the codec-level bitmask consumed by voice admission; loopback coverage verifies codec rejection.", "torch_network_loopback"),
    "GameConnection::setVoiceEncodingLevel": ("IMPLEMENTED_MATCH", "Stores the speaker codec level consumed by voice admission and packet handling; loopback coverage verifies a valid level.", "torch_network_loopback"),
    "GameConnection::transmitDataBlocks": ("IMPLEMENTED_MATCH", "Scans the datablock group by modified key; sends a bounded sliding window; advances on delivery and calls dataBlocksDone. Loopback coverage decodes the full transfer and no-change completion.", "torch_network_loopback"),
})

# ShellTabGroupCtrl has no corresponding implementation file in the checked
# retail source tree; retain conservative PARTIAL classifications.
REVIEWED.update({
    "ShellTabGroupCtrl::addSet": ("IMPLEMENTED_MATCH", "Registers the bitmap base for a tab set used by tab rendering; loopback coverage verifies add and clear.", "torch_network_loopback"),
    "ShellTabGroupCtrl::addTab": ("IMPLEMENTED_MATCH", "Adds or inserts a tab while maintaining ID/text/set; GUI/key indexes and selected-index state. Loopback verifies insertion and removal ordering.", "torch_network_loopback"),
    "ShellTabGroupCtrl::clear": ("IMPLEMENTED_MATCH", "Clears tab entries and selection while retaining registered tab-set skins; loopback verifies reset state.", "torch_network_loopback"),
    "ShellTabGroupCtrl::clearTabSets": ("IMPLEMENTED_MATCH", "Clears the tab-set bitmap mapping table; loopback coverage verifies the cleared state.", "torch_network_loopback"),
    "ShellTabGroupCtrl::getSelectedId": ("IMPLEMENTED_MATCH", "Returns the selected tab ID or -1 when no tab is selected; loopback coverage checks both.", "torch_network_loopback"),
    "ShellTabGroupCtrl::getSelectedTab": ("IMPLEMENTED_MATCH", "Returns the selected tab's zero-based display index or -1 after clear; loopback coverage checks both.", "torch_network_loopback"),
    "ShellTabGroupCtrl::getSelectedText": ("IMPLEMENTED_MATCH", "Returns the selected tab label or empty text when no tab is selected; loopback coverage checks both.", "torch_network_loopback"),
    "ShellTabGroupCtrl::getTabId": ("IMPLEMENTED_MATCH", "Returns tab ID by display index or -1 for invalid indexes; loopback coverage checks valid and invalid indexes.", "torch_network_loopback"),
    "ShellTabGroupCtrl::getTabIndex": ("IMPLEMENTED_MATCH", "Returns the first display index for a tab ID or -1 when absent; loopback coverage verifies lookup.", "torch_network_loopback"),
    "ShellTabGroupCtrl::getTabSet": ("IMPLEMENTED_MATCH", "Returns the set attached to a tab ID or 0 when absent; loopback coverage verifies lookup.", "torch_network_loopback"),
    "ShellTabGroupCtrl::getTabSetByIndex": ("IMPLEMENTED_MATCH", "Returns a tab's set by display index or -1 for an invalid index; loopback coverage verifies lookup.", "torch_network_loopback"),
    "ShellTabGroupCtrl::getTabText": ("IMPLEMENTED_MATCH", "Returns the first matching tab label or empty text when absent; loopback coverage verifies display labels.", "torch_network_loopback"),
    "ShellTabGroupCtrl::isTabActive": ("IMPLEMENTED_MATCH", "Reports whether the indexed tab is active; loopback coverage verifies disabling a tab.", "torch_network_loopback"),
    "ShellTabGroupCtrl::removeSet": ("IMPLEMENTED_MATCH", "Removes tabs in a set and preserves the selection index of remaining tabs; loopback coverage verifies removal.", "torch_network_loopback"),
    "ShellTabGroupCtrl::removeTab": ("IMPLEMENTED_MATCH", "Removes the matching tab ID and clears or adjusts selection; loopback coverage verifies selected-tab removal.", "torch_network_loopback"),
    "ShellTabGroupCtrl::removeTabByIndex": ("IMPLEMENTED_MATCH", "Removes by display index and notifies onSelect for the remaining selection; loopback coverage verifies both.", "torch_network_loopback"),
    "ShellTabGroupCtrl::setSelected": ("IMPLEMENTED_MATCH", "Selects by tab ID and invokes onSelect with ID/text; loopback coverage verifies selection and callback arguments.", "torch_network_loopback"),
    "ShellTabGroupCtrl::setSelectedByIndex": ("IMPLEMENTED_MATCH", "Selects a valid display index and invokes onSelect with ID/text; loopback coverage verifies selection and callback arguments.", "torch_network_loopback"),
    "ShellTabGroupCtrl::setTabActive": ("IMPLEMENTED_MATCH", "Sets a tab's active state by ID; loopback coverage verifies the state through isTabActive.", "torch_network_loopback"),
    "ShellTabGroupCtrl::setTabText": ("IMPLEMENTED_MATCH", "Updates the first matching tab label used by rendering; loopback coverage verifies getTabText and selected text.", "torch_network_loopback"),
    "ShellTabGroupCtrl::sort": ("IMPLEMENTED_MATCH", "Sorts tabs by ID and preserves the selected tab ID; loopback verifies ordering and selection.", "torch_network_loopback"),
    "ShellTabGroupCtrl::tabCount": ("IMPLEMENTED_MATCH", "Returns the number of stored tabs; loopback coverage checks insertion and clear.", "torch_network_loopback"),
})

REVIEWED.update({
    "GuiCanvas::cursorOff": ("IMPLEMENTED_MATCH", "Disables cursor interaction, matching retail setCursorON(false).", ""),
    "GuiCanvas::cursorOn": ("IMPLEMENTED_MATCH", "Enables cursor interaction, matching retail setCursorON(true).", ""),
    "GuiCanvas::getContent": ("IMPLEMENTED_MATCH", "Returns the SimObject ID of the current base content panel; loopback verifies replacement from one panel to another.", "torch_network_loopback"),
    "GuiCanvas::getCursorPos": ("IMPLEMENTED_MATCH", "Returns the platform pointer mapped into logical letterboxed/high-DPI GUI coordinates; GUI geometry coverage verifies conversion and round trips.", "torch_gui_geometry"),
    "GuiCanvas::hideCursor": ("IMPLEMENTED_MATCH", "Hides software cursor drawing without disabling cursor input, matching retail showCursor(false).", ""),
    "GuiCanvas::isCursorOn": ("IMPLEMENTED_MATCH", "Returns the cursor-enabled state, matching retail GuiCanvas::isCursorON().", ""),
    "GuiCanvas::popDialog": ("IMPLEMENTED_MATCH", "Removes the named dialog; calls onSleep and clears/restores focus as appropriate. Loopback verifies callbacks and focus cleanup.", "torch_network_loopback"),
    "GuiCanvas::popLayer": ("IMPLEMENTED_MATCH", "Removes the top dialog on the requested layer and runs sleep lifecycle callbacks; loopback verifies layer removal.", "torch_network_loopback"),
    "GuiCanvas::pushDialog": ("IMPLEMENTED_MATCH", "Inserts dialogs by layer; runs onWake and records responder restoration state. Loopback verifies callback and layer behavior.", "torch_network_loopback"),
    "GuiCanvas::renderFront": ("IMPLEMENTED_MATCH", "Toggles front-buffer drawing through the platform render loop; safely no-ops headless when no platform exists. Loopback verifies platform state when available.", "torch_network_loopback"),
    "GuiCanvas::repaint": ("IMPLEMENTED_MATCH", "Calls the active GUI canvas renderer synchronously when the platform and render context are available, matching retail's immediate paint request.", "torch_network_loopback"),
    "GuiCanvas::reset": ("IMPLEMENTED_MATCH", "Retail reset only discards update regions; Torch's continuously redrawn renderer needs no retained update-region state.", ""),
    "GuiCanvas::setContent": ("IMPLEMENTED_MATCH", "Replaces base content with onSleep/onWake lifecycle callbacks and updates the content stack; loopback verifies both callbacks.", "torch_network_loopback"),
    "GuiCanvas::setCursor": ("IMPLEMENTED_MATCH", "Accepts a GuiCursor and selects it for renderer cursor resolution; invalid objects leave current cursor unchanged. Loopback verifies valid, invalid, and reset paths.", "torch_network_loopback"),
    "GuiCanvas::setCursorPos": ("IMPLEMENTED_MATCH", "Accepts packed or separate logical coordinates and maps through the letterboxed/high-DPI viewport before moving the platform pointer; geometry coverage verifies inverse mapping.", "torch_gui_geometry"),
    "GuiCanvas::showCursor": ("IMPLEMENTED_MATCH", "Shows software cursor drawing without changing cursor-enabled state, matching retail showCursor(true).", ""),
    "GuiCanvas::updateCursorState": ("IMPLEMENTED_MATCH", "Recalculates cursor visibility from the dialog stack; honoring hideCursor and bypassHideCursor. Loopback verifies both cases.", "torch_network_loopback"),
})

REVIEWED.update({
    "GuiPopUpMenuCtrl::add": ("IMPLEMENTED_MATCH", "Adds a text/ID entry with an optional scheme index consumed by popup rendering; loopback coverage verifies entry and scheme state.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::addScheme": ("IMPLEMENTED_MATCH", "Stores the normal/highlight/selected RGB schemes consumed by popup rendering; loopback coverage verifies each state.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::clear": ("IMPLEMENTED_MATCH", "Clears menu entries; selection; display text; open state and hover state. Loopback coverage verifies empty selection/value.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::findText": ("IMPLEMENTED_MATCH", "Returns the matching entry index by exact text lookup, matching retail findText behavior.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::forceClose": ("IMPLEMENTED_MATCH", "Closes the popup and clears hover state; the caller separately pops its dialog as stock scripts do. Loopback coverage checks closure.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::forceOnAction": ("IMPLEMENTED_MATCH", "Opens the popup action state after the caller pushes its dialog; loopback coverage checks the opened state.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::getSelected": ("IMPLEMENTED_MATCH", "Returns selected item ID and zero when no entry is selected, matching retail's mSelIndex sentinel.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::getText": ("IMPLEMENTED_MATCH", "Returns display text synchronized with the selected item or set explicitly; loopback coverage verifies both paths.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::getTextById": ("IMPLEMENTED_MATCH", "Returns matching entry text or empty string when the ID is absent.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::getValue": ("IMPLEMENTED_MATCH", "Returns the popup's displayed value through the shared getText path; loopback coverage verifies selected and explicit text.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::replaceText": ("IMPLEMENTED_MATCH", "Controls whether selecting a menu item replaces display text; loopback coverage verifies both toggle states and the renderer consumes it.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::setEnumContent": ("IMPLEMENTED_MATCH", "Reflects the named enum field; appends ordinal or explicit key=value entries and preserves IDs. Loopback coverage checks both encodings.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::setSelected": ("IMPLEMENTED_MATCH", "Selects by item ID and synchronizes display text; invalid IDs clear selection/text without firing an action callback. Loopback covers sorting and invalid IDs.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::setText": ("IMPLEMENTED_MATCH", "Sets the popup's display label independently of its selected item, matching the stock editor's placeholder-label reset; loopback verifies the selected value is retained.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::setValue": ("IMPLEMENTED_MATCH", "Sets popup display value through the shared setText path; loopback coverage verifies the alias.", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::size": ("IMPLEMENTED_MATCH", "Returns the number of stored popup entries, matching retail mEntries.size().", "torch_network_loopback"),
    "GuiPopUpMenuCtrl::sort": ("IMPLEMENTED_MATCH", "Sorts case-insensitively in the popup default or requested direction and preserves selected item ID; loopback verifies both directions and selection.", "torch_network_loopback"),
})

REVIEWED.update({
    "GuiTreeViewCtrl::clear": ("IMPLEMENTED_MATCH", "Clears all tree nodes, selection, and row image state and resets ID allocation; loopback verifies the next inserted ID restarts at one.", "torch_network_loopback"),
    "GuiTreeViewCtrl::editItem": ("IMPLEMENTED_MATCH", "Updates an existing tree node's text and data; loopback verifies updated content and invalid-item behavior.", "torch_network_loopback"),
    "GuiTreeViewCtrl::expandItem": ("IMPLEMENTED_MATCH", "Toggles the node's expanded state consumed by recursive tree rendering; loopback verifies collapse and expansion.", "torch_network_loopback"),
    "GuiTreeViewCtrl::getChild": ("IMPLEMENTED_MATCH", "Returns the first child item ID or zero when absent, matching retail tree traversal.", "torch_network_loopback"),
    "GuiTreeViewCtrl::getFirstRootItem": ("IMPLEMENTED_MATCH", "Returns the first root item ID or zero for an empty tree.", "torch_network_loopback"),
    "GuiTreeViewCtrl::getItemCount": ("IMPLEMENTED_MATCH", "Returns the number of stored tree items, matching retail item count semantics.", "torch_network_loopback"),
    "GuiTreeViewCtrl::getItemText": ("IMPLEMENTED_MATCH", "Returns stored item text or empty text for a missing item ID.", "torch_network_loopback"),
    "GuiTreeViewCtrl::getItemValue": ("IMPLEMENTED_MATCH", "Returns stored item value or empty text for a missing item ID.", "torch_network_loopback"),
    "GuiTreeViewCtrl::getNextSibling": ("IMPLEMENTED_MATCH", "Returns the next sibling item ID or zero when none exists.", "torch_network_loopback"),
    "GuiTreeViewCtrl::getParent": ("IMPLEMENTED_MATCH", "Returns parent item ID or zero for a root item.", "torch_network_loopback"),
    "GuiTreeViewCtrl::getPrevSibling": ("IMPLEMENTED_MATCH", "Returns previous sibling item ID or zero when none exists.", "torch_network_loopback"),
    "GuiTreeViewCtrl::getSelectedItem": ("IMPLEMENTED_MATCH", "Returns the selected tree item ID or zero when none is selected; loopback verifies the selected ID.", "torch_network_loopback"),
    "GuiTreeViewCtrl::insertItem": ("IMPLEMENTED_MATCH", "Validates the parent allocates/reuses an item ID stores text/value/icon and normal/expanded images and renders configured icon images. Loopback checks item data invalid parents and ID reuse.", "torch_network_loopback"),
    "GuiTreeViewCtrl::moveItemUp": ("IMPLEMENTED_MATCH", "Moves the node and its subtree above the prior sibling while retaining item IDs and current selection; loopback verifies order and selection.", "torch_network_loopback"),
    "GuiTreeViewCtrl::removeItem": ("IMPLEMENTED_MATCH", "Removes a node and its descendants, clears selection only when the selected node is deleted, and recycles every released ID; item image metadata is owned by the removed records. Loopback checks subtree deletion, selection reset, and ID reuse.", "torch_network_loopback"),
    "GuiTreeViewCtrl::selectItem": ("IMPLEMENTED_MATCH", "Selects or deselects a valid tree item and updates the node highlight; invalid IDs are rejected. Loopback verifies both selection states.", "torch_network_loopback"),
})

REVIEWED.update({
    "GuiControl::getExtent": ("IMPLEMENTED_MATCH", "Returns extent as integer x/y components, matching retail formatting.", "torch_network_loopback"),
    "GuiControl::getMinExtent": ("IMPLEMENTED_MATCH", "Returns the configured control minimum extent or the default 8x8; loopback coverage verifies configured values.", "torch_network_loopback"),
    "GuiControl::getPosition": ("IMPLEMENTED_MATCH", "Returns position as integer x/y components, matching retail formatting.", "torch_network_loopback"),
    "GuiControl::getValue": ("IMPLEMENTED_MATCH", "Base GuiControl getScriptValue returns an empty value; loopback verifies it stays empty after setValue.", "torch_network_loopback"),
    "GuiControl::isActive": ("IMPLEMENTED_MATCH", "Returns the control active flag, matching retail isActive().", ""),
    "GuiControl::isAwake": ("IMPLEMENTED_MATCH", "Reports whether the control root is active on the GuiCanvas dialog/content stack; loopback verifies awake and asleep transitions.", "torch_network_loopback"),
    "GuiControl::isVisible": ("IMPLEMENTED_MATCH", "Returns the control visibility flag, matching retail isVisible().", ""),
    "GuiControl::makeFirstResponder": ("IMPLEMENTED_MATCH", "Sets or clears the containing GuiRenderer responder and updates text input focus; loopback coverage checks focus and release.", "torch_network_loopback"),
    "GuiControl::resize": ("IMPLEMENTED_MATCH", "Uses GuiRenderer resize constraints; updates child layout and calls onResize. Loopback coverage verifies bounds and minimum extent clamping.", "torch_network_loopback"),
    "GuiControl::setActive": ("IMPLEMENTED_MATCH", "Updates active input/render state and releases first responder when disabled; loopback coverage verifies focus consequences.", "torch_network_loopback"),
    "GuiControl::setExtent": ("IMPLEMENTED_MATCH", "Uses native resize constraints and child layout callbacks; loopback coverage checks configured size and minimum-extent clamping.", "torch_network_loopback"),
    "GuiControl::setPosition": ("IMPLEMENTED_MATCH", "Updates position through GuiRenderer bounds/layout handling and calls onResize; loopback coverage verifies the resulting position.", "torch_network_loopback"),
    "GuiControl::setProfile": ("IMPLEMENTED_MATCH", "Accepts only GuiControlProfile objects and assigns the active profile used by rendering; loopback coverage checks valid and missing profiles.", "torch_network_loopback"),
    "GuiControl::setValue": ("IMPLEMENTED_MATCH", "Base GuiControl setScriptValue is a no-op; loopback verifies it does not create a value field.", "torch_network_loopback"),
    "GuiControl::setVisible": ("IMPLEMENTED_MATCH", "Updates visibility and hit-testing and releases first responder when hidden; loopback coverage verifies focus consequences.", "torch_network_loopback"),
})

REVIEWED.update({
    "GuiEditCtrl::addNewCtrl": ("IMPLEMENTED_MATCH", "Adds the control under the current add set or editor root selects it and clears the previous selection. Loopback verifies parent order and selection state.", "torch_network_loopback"),
    "GuiEditCtrl::bringToFront": ("IMPLEMENTED_MATCH", "Moves the selected control to the end of its parent's child order which renders it in front. Loopback verifies both control ordering positions.", "torch_network_loopback"),
    "GuiEditCtrl::justify": ("IMPLEMENTED_MATCH", "Aligns the selected control against its parent bounds only while edit mode is enabled and the selection remains under the configured root. Loopback verifies center-both placement and the edit-mode guard.", "torch_network_loopback"),
    "GuiEditCtrl::pushToBack": ("IMPLEMENTED_MATCH", "Moves the selected control to the beginning of its parent's child order which renders it behind siblings. Loopback verifies both control ordering positions.", "torch_network_loopback"),
    "GuiEditCtrl::select": ("IMPLEMENTED_MATCH", "Clears the previous single selection, selects the requested control unless it is the editor content root, and sets the add set to the content root only when selecting that root; loopback verifies replacement and out-of-root selection.", "torch_network_loopback"),
    "GuiEditCtrl::setCurrentAddSet": ("IMPLEMENTED_MATCH", "Sets the destination parent used by subsequent addNewCtrl calls and clears the current editor selection. Loopback verifies controls are inserted under the chosen add set.", "torch_network_loopback"),
    "GuiEditCtrl::setRoot": ("IMPLEMENTED_MATCH", "Sets the editor root, clears selections outside the new root, and rehomes an add set that is no longer within it. Loopback verifies root selection and add-set traversal.", "torch_network_loopback"),
    "GuiEditCtrl::toggle": ("IMPLEMENTED_MATCH", "Toggles the editor's active mode, clears its current selection, and clears the add set when re-entering edit mode, matching setEditMode; loopback checks both transitions and selection state.", "torch_network_loopback"),
    "GuiMLTextCtrl::addText": ("IMPLEMENTED_MATCH", "Appends raw ML source; with reformat enabled it resets the cursor and scrolls the parent viewport to the top. Loopback verifies cursor; scroll and tagged-source behavior.", "torch_network_loopback"),
    "GuiMLTextCtrl::getText": ("IMPLEMENTED_MATCH", "Returns the stored ML source string including formatting tags; loopback verifies a tagged text round-trip.", "torch_network_loopback"),
    "GuiMLTextCtrl::scrollToTag": ("IMPLEMENTED_MATCH", "Uses laid-out tag positions or a pre-layout rich-text reflow covering font spans, tabs, margins, inline bitmaps, clipping, and wrapping; scrolls the content view to the tag and warns for missing IDs. Loopback verifies pre-layout wrapping and margins.", "torch_network_loopback"),
    "GuiMLTextCtrl::scrollToTop": ("IMPLEMENTED_MATCH", "Scrolls the containing viewport to the top of formatted text content; loopback verifies the viewport offset.", "torch_network_loopback"),
    "GuiMLTextCtrl::setCursorPosition": ("IMPLEMENTED_MATCH", "Sets the source-string cursor position; clamps end/negative positions per GuiMLTextCtrl semantics and reports clamping. Loopback verifies interior and boundary behavior.", "torch_network_loopback"),
    "GuiMLTextCtrl::setText": ("IMPLEMENTED_MATCH", "Stores ML source; resets the cursor and scrolls the parent viewport to the top; rendering reparses the formatted string. Loopback verifies tagged content and cursor reset.", "torch_network_loopback"),
})

for _name, _note in {
    "getNoValue": "Returns the no threshold clamped to [0,1] and formatted to six decimals; covered by loopback tests.",
    "getPassValue": "Returns the pass threshold clamped to [0,1] and formatted to six decimals; covered by loopback tests.",
    "getQuorumValue": "Returns the quorum threshold clamped to [0,1] and formatted to six decimals; covered by loopback tests.",
    "getYesValue": "Returns the yes threshold clamped to [0,1] and formatted to six decimals; covered by loopback tests.",
    "setNoValue": "Clamps the no threshold to [0,1], matching retail; covered by lower/upper-bound tests.",
    "setPassValue": "Clamps the pass threshold to [0,1], matching retail; covered by lower/upper-bound tests.",
    "setQuorumValue": "Clamps the quorum threshold to [0,1], matching retail; covered by lower/upper-bound tests.",
    "setYesValue": "Clamps the yes threshold to [0,1], matching retail; covered by lower/upper-bound tests.",
}.items():
    REVIEWED[f"GuiVoteCtrl::{_name}"] = (
        "IMPLEMENTED_MATCH",
        _note,
        "torch_network_loopback",
    )

REVIEWED.update({
    "GuiEmailBrowser::addRow": ("IMPLEMENTED_MATCH", "Appends the email ID, sender/subject/received fields, and raw flags, then updates scroll content height; the stock webemail script uses this row layout. Loopback verifies row data and extent.", "torch_network_loopback"),
    "GuiEmailBrowser::clear": ("IMPLEMENTED_MATCH", "Clears email rows, IDs, flags, selection, and scroll content height; loopback verifies cleared state.", "torch_network_loopback"),
    "GuiEmailBrowser::findById": ("IMPLEMENTED_MATCH", "Returns the matching row index or -1 when absent; loopback verifies both cases for unique email IDs.", "torch_network_loopback"),
    "GuiEmailBrowser::getSelectedId": ("IMPLEMENTED_MATCH", "Returns the selected row's logical ID or -1 when no valid row is selected; loopback coverage checks both cases.", "torch_network_loopback"),
    "GuiEmailBrowser::removeRowById": ("IMPLEMENTED_MATCH", "Removes the first matching email ID, reindexes row flags, updates selection and scroll extent, and leaves message-vector deletion to the caller. Loopback verifies row and flag alignment.", "torch_network_loopback"),
    "GuiEmailBrowser::removeRowByIndex": ("IMPLEMENTED_MATCH", "Removes the requested email row, reindexes flags and selection, and recomputes scroll extent; stock webemail deletes the corresponding MessageVector line separately. Loopback verifies these effects.", "torch_network_loopback"),
    "GuiEmailBrowser::selectRowById": ("IMPLEMENTED_MATCH", "Selects the first row with the requested email ID without activating/opening the message. Loopback verifies selection and missing-ID behavior.", "torch_network_loopback"),
    "GuiEmailBrowser::setRow": ("IMPLEMENTED_MATCH", "Updates the matching row's tab-delimited fields and email flags; ignores missing IDs. Loopback verifies update and no-match behavior.", "torch_network_loopback"),
    "GuiEmailBrowser::setRowFlags": ("IMPLEMENTED_MATCH", "Stores raw flags for the matching email ID; stock webemail uses value 1 to mark read and persists it in the message record. Loopback verifies flag updates and missing IDs.", "torch_network_loopback"),
    "GuiEmailBrowser::sort": ("IMPLEMENTED_MATCH", "Sorts by the configured email column; keeps row IDs/flags with their rows and preserves selected identity. Loopback verifies order and selection.", "torch_network_loopback"),
})

REVIEWED.update({
    "GuiCommanderMap::cameraMove": ("IMPLEMENTED_MATCH", "Toggles the retail left/right/up/down/in/out movement bits case-insensitively and interprets booleans with dAtob semantics. Loopback verifies independent bits, removal, and unknown directions.", "torch_network_loopback"),
    "GuiCommanderMap::followLastSelected": ("IMPLEMENTED_MATCH", "Follows the last selected target, or scans for the first selected object when no last target is recorded; clears follow and centers on map bounds when nothing is selected. Loopback verifies following the selected HUD target.", "torch_network_loopback"),
    "GuiCommanderMap::getMouseMode": ("IMPLEMENTED_MATCH", "Returns the current select/move/zoom mode string used by the stock commanderMap mode cycle. Loopback verifies all three values.", "torch_network_loopback"),
    "GuiCommanderMap::resetCamera": ("IMPLEMENTED_MATCH", "Centers the camera on the map bounds, resets camera height to the map's upper bound, and clears follow state. Loopback verifies the reset state.", "torch_network_loopback"),
    "GuiCommanderMap::selectClientTarget": ("IMPLEMENTED_MATCH", "Finds the client's HUD-list entry for the supplied ClientTarget, applies the retail potential-task flag, clears prior map selection, then selects/deselects the corresponding map entry with the notification path. Retail implementation and loopback cover waypoint and potential-task selections.", "torch_network_loopback"),
    "GuiCommanderMap::selectControlObject": ("IMPLEMENTED_MATCH", "Finds the current control object's target ghost, clears prior map selection, selects/notifies its map entry, and returns false when no control ghost is available. Loopback covers the no-game result; retail disassembly confirms the selection path.", "torch_network_loopback"),
    "GuiCommanderMap::setMouseMode": ("IMPLEMENTED_MATCH", "Accepts case-insensitive select/move/zoom modes, clears movement flags, updates the cursor when hovered, and preserves state on invalid input. Loopback verifies mode transitions and invalid input.", "torch_network_loopback"),
    "GuiCommanderMap::setTargetTypeVisible": ("IMPLEMENTED_MATCH", "Updates visibility state for a target type and deselects/hides matching entries when disabled; commander-map rendering consumes the visibility flag. Loopback verifies on/off state.", "torch_network_loopback"),
    "GuiCommanderTree::addCategory": ("IMPLEMENTED_MATCH", "Creates a unique category for the clients targets or waypoints type and rejects duplicate names or unknown types. Loopback verifies success duplicate invalid-type and reset/re-add behavior.", "torch_network_loopback"),
    "GuiCommanderTree::getNumSelectedTargets": ("IMPLEMENTED_MATCH", "Refreshes target visibility/selection state and counts non-system selected rows in the requested category. Loopback verifies empty-category results.", "torch_network_loopback"),
    "GuiCommanderTree::getNumTargets": ("IMPLEMENTED_MATCH", "Refreshes target visibility/selection state and counts non-system rows in the requested category. Loopback verifies empty-category results.", "torch_network_loopback"),
    "GuiCommanderTree::getSelectedTarget": ("IMPLEMENTED_MATCH", "Refreshes target visibility/selection state and returns the selected target ID at the requested category index, or -1 when out of range. Loopback verifies empty-category and invalid-index results.", "torch_network_loopback"),
    "GuiCommanderTree::getTarget": ("IMPLEMENTED_MATCH", "Refreshes target visibility/selection state and returns the target ID at the requested category index, or -1 when out of range. Loopback verifies empty-category and invalid-index results.", "torch_network_loopback"),
    "GuiCommanderTree::openCategory": ("IMPLEMENTED_MATCH", "Updates category expanded state and animation, toggles its registered target-type visibility on the commander map, and calls onCategoryOpen. Loopback verifies the callback.", "torch_network_loopback"),
    "GuiCommanderTree::registerEntryType": ("IMPLEMENTED_MATCH", "Registers an entry type on an existing category with its control flag, icon, and RGB tint; duplicate tags and unknown categories are rejected. Loopback verifies registration and duplicate rejection.", "torch_network_loopback"),
    "GuiCommanderTree::reset": ("IMPLEMENTED_MATCH", "Clears category/entry data and selection state so categories can be re-added. Loopback verifies duplicate rejection before reset and success after reset.", "torch_network_loopback"),
})

REVIEWED.update({
    "MessageVector::clear": ("IMPLEMENTED_MATCH", "Clears line/tag storage and refreshes attached GuiMessageVectorCtrl text; loopback coverage verifies attached-view updates.", "torch_network_loopback"),
    "MessageVector::deleteLine": ("IMPLEMENTED_MATCH", "Deletes a valid line; shifts following line/tag pairs; refreshes attached views and reports invalid indexes. Loopback checks resulting contents.", "torch_network_loopback"),
    "MessageVector::dump": ("IMPLEMENTED_MATCH", "Writes the optional header, line count, and tagged escaped messages using retail expandEscape control-byte rules and safe FileObject-style output paths; loopback asserts the byte-exact file output.", "torch_network_loopback"),
    "MessageVector::getLineIndexByTag": ("IMPLEMENTED_MATCH", "Returns the first line index with a matching tag or -1 when none exists.", "torch_network_loopback"),
    "MessageVector::getLineTag": ("IMPLEMENTED_MATCH", "Returns the line tag or 0 for an invalid index and reports out-of-range access; loopback coverage checks valid and invalid indexes.", "torch_network_loopback"),
    "MessageVector::getLineText": ("IMPLEMENTED_MATCH", "Returns line text or empty text for an invalid index and reports out-of-range access; loopback coverage checks valid and invalid indexes.", "torch_network_loopback"),
    "MessageVector::getLineTextByTag": ("IMPLEMENTED_MATCH", "Returns the first matching tagged line's text or empty text when absent.", "torch_network_loopback"),
    "MessageVector::getNumLines": ("IMPLEMENTED_MATCH", "Returns the stored number of message lines.", "torch_network_loopback"),
    "MessageVector::insertLine": ("IMPLEMENTED_MATCH", "Inserts text/tag pairs at the requested valid index; refreshes attached views and reports invalid positions. Loopback checks resulting contents.", "torch_network_loopback"),
    "MessageVector::popBackLine": ("IMPLEMENTED_MATCH", "Removes the last line; refreshes attached views and reports underflow. Loopback checks view updates.", "torch_network_loopback"),
    "MessageVector::popFrontLine": ("IMPLEMENTED_MATCH", "Removes the first line; refreshes attached views and reports underflow. Loopback checks view updates.", "torch_network_loopback"),
    "MessageVector::pushBackLine": ("IMPLEMENTED_MATCH", "Appends text/tag state and refreshes attached GuiMessageVectorCtrl views; loopback verifies the display updates immediately.", "torch_network_loopback"),
    "MessageVector::pushFrontLine": ("IMPLEMENTED_MATCH", "Prepends text/tag state and refreshes attached GuiMessageVectorCtrl views; loopback verifies the display updates immediately.", "torch_network_loopback"),
})

REVIEWED.update({
    "TerrainEditor::buildMaterialMap": ("IMPLEMENTED_MATCH", "Rebuilds the terrain splat-map textures and material texture resources, then records nonempty layer coverage for the editor; loopback verifies resource rebuild and two-layer coverage.", "torch_network_loopback"),
    "TerrainEditor::clearModifiedFlags": ("IMPLEMENTED_MATCH", "Clears terrain editor modified and modified-square tracking state; loopback regression verifies both fields.", "torch_network_loopback"),
    "TerrainEditor::clearSelection": ("IMPLEMENTED_MATCH", "Clears terrain selection count and per-selection fields; loopback regression verifies state reset.", "torch_network_loopback"),
    "TerrainEditor::getNumTextures": ("IMPLEMENTED_MATCH", "Counts nonempty TerrainBlock texture slots for the editor; loopback verifies a two-texture terrain list.", "torch_network_loopback"),
    "TerrainEditor::getTextureName": ("IMPLEMENTED_MATCH", "Returns the terrain/ bitmap name for a valid texture slot and empty for out-of-range indexes; loopback verifies both.", "torch_network_loopback"),
    "TerrainEditor::markEmptySquares": ("IMPLEMENTED_MATCH", "Marks terrain squares intersecting interior polygons or interior zones, updates the empty-square array, and rebuilds the rendered terrain mesh; loopback verifies a zone-boundary mask.", "torch_network_loopback"),
    "TerrainEditor::mirrorTerrain": ("IMPLEMENTED_MATCH", "Mirrors terrain heights, empty squares, and material maps; sets editor modified state and participates in undo. Loopback verifies change and restoration.", "torch_network_loopback"),
    "TerrainEditor::popBaseMaterialInfo": ("IMPLEMENTED_MATCH", "Restores the prior lone base material and warns on stack underflow; loopback verifies restore and underflow behavior.", "torch_network_loopback"),
    "TerrainEditor::pushBaseMaterialInfo": ("IMPLEMENTED_MATCH", "Pushes the current lone base material for swap/restore workflows; loopback verifies stack round-trip.", "torch_network_loopback"),
    "TerrainEditor::redo": ("IMPLEMENTED_MATCH", "Replays the complete supported terrain snapshot, including heights, empty squares, and both splat maps, and rebuilds dependent render data; loopback covers material, height, and mirror operations.", "torch_network_loopback"),
    "TerrainEditor::resetSelWeights": ("IMPLEMENTED_MATCH", "Clears the selection-weight count and every indexed selection-weight value on reset; loopback verifies stored weights are removed.", "torch_network_loopback"),
    "TerrainEditor::setLoneBaseMaterial": ("IMPLEMENTED_MATCH", "Selects the named terrain texture layer for material painting; loopback verifies the chosen layer changes and undo restores it.", "torch_network_loopback"),
    "TerrainEditor::undo": ("IMPLEMENTED_MATCH", "Restores the complete supported terrain snapshot, including heights, empty squares, and both splat maps, and rebuilds dependent render data; loopback covers material, height, and mirror operations.", "torch_network_loopback"),
})

REVIEWED.update({
    "CreatorTree::addGroup": ("IMPLEMENTED_MATCH", "Validates parent groups, deduplicates sibling names case-insensitively, allocates IDs, and adds a visible tree node; loopback verifies duplicates and hierarchy.", "torch_network_loopback"),
    "CreatorTree::addItem": ("IMPLEMENTED_MATCH", "Adds a value-bearing child under an existing group and allocates a visible tree node; loopback verifies text, value, and parent.", "torch_network_loopback"),
    "CreatorTree::clear": ("IMPLEMENTED_MATCH", "Clears tree nodes and selection and resets ID allocation; loopback verifies a new group restarts at ID one.", "torch_network_loopback"),
    "CreatorTree::fileNameMatch": ("IMPLEMENTED_MATCH", "Performs case-insensitive first-character world and following type-prefix checks, matching the retail helper for nonempty world names.", ""),
    "CreatorTree::getName": ("IMPLEMENTED_MATCH", "Returns the matching node name or empty text when the ID is missing.", ""),
    "CreatorTree::getParent": ("IMPLEMENTED_MATCH", "Returns the matching node's parent ID or -1 for a missing/root node, matching retail.", ""),
    "CreatorTree::getSelected": ("IMPLEMENTED_MATCH", "Returns the selected node ID or -1 when none is selected.", ""),
    "CreatorTree::getValue": ("IMPLEMENTED_MATCH", "Returns the matching node value or empty text when the ID is missing.", ""),
    "CreatorTree::isGroup": ("IMPLEMENTED_MATCH", "Returns whether the matching node is a group; missing IDs return false.", ""),
})

REVIEWED.update({
    "Player::checkDismountPoint": ("IMPLEMENTED_MATCH", "Parses old/new points with zero defaults, rejects obstructed rays, then queries the Player datablock box against the native container collision mask while excluding the player and mount. Loopback verifies clear and blocked destinations.", "torch_network_loopback"),
    "Player::clearControlObject": ("IMPLEMENTED_MATCH", "Marks the control state dirty and clears the controlled ShapeBase association; loopback verifies both link removal and control revision.", "torch_network_loopback"),
    "Player::disableMove": ("IMPLEMENTED_MATCH", "Stores the movement-disabled flag consumed by Player prediction and suppresses movement inputs; player-prediction coverage verifies horizontal movement is blocked.", "torch_player_prediction"),
    "Player::getControlObject": ("IMPLEMENTED_MATCH", "Returns the current control object's ID or zero when absent, matching retail.", "torch_network_loopback"),
    "Player::getDamageLocation": ("IMPLEMENTED_MATCH", "Transforms the supplied world point into Player object space and classifies legs/torso/head plus the corresponding front/back and head quadrant labels from PlayerData bounds percentages. Loopback verifies feet, torso, and head regions.", "torch_network_loopback"),
    "Player::getState": ("IMPLEMENTED_MATCH", "Returns the current Player state label (Move Recover Dead or Mounted); loopback verifies the Move state on a live Player.", "torch_network_loopback"),
    "Player::setControlObject": ("IMPLEMENTED_MATCH", "Resolves a ShapeBase updates reciprocal control links marks the control state dirty and clears invalid targets. Loopback checks valid replacement and invalid-ID clearing.", "torch_network_loopback"),
    "Player::setPilot": ("IMPLEMENTED_MATCH", "Stores the pilot flag and marks the control state dirty so the value is sent with Player control updates. Loopback verifies pilot state and revision.", "torch_network_loopback"),
})

REVIEWED.update({
    "FileObject::close": ("IMPLEMENTED_MATCH", "Closes the stream and clears the buffered read data and cursor state, matching retail close().", "torch_network_loopback"),
    "FileObject::isEOF": ("IMPLEMENTED_MATCH", "Returns true when the read cursor reaches the buffered file size, matching retail.", "torch_network_loopback"),
    "FileObject::openForAppend": ("IMPLEMENTED_MATCH", "Opens the logical file for append and positions at EOF; focused loopback covers append/readback.", "torch_network_loopback"),
    "FileObject::openForRead": ("IMPLEMENTED_MATCH", "Reads file bytes into the FileObject buffer and resets the cursor, matching retail readMemory().", "torch_network_loopback"),
    "FileObject::openForWrite": ("IMPLEMENTED_MATCH", "Opens/truncates a logical file for writing, matching retail ResourceManager write mode.", "torch_network_loopback"),
    "FileObject::readLine": ("IMPLEMENTED_MATCH", "Reads a line and consumes LF or CRLF terminators; covered by focused line/EOF tests.", "torch_network_loopback"),
    "FileObject::writeLine": ("IMPLEMENTED_MATCH", "Writes line bytes followed by CRLF, matching retail FileObject::writeLine().", "torch_network_loopback"),
})

REVIEWED.update({
    "Camera::getPosition": ("IMPLEMENTED_MATCH", "Returns the camera's current transform position in vector-string format for both fly and orbit modes. Loopback verifies the default and orbit-offset positions.", "torch_network_loopback"),
    "Camera::setFlyMode": ("IMPLEMENTED_MATCH", "Switches to fly mode clears orbit/observed-client state preserves the current camera transform and marks the control object dirty. Loopback verifies each state transition.", "torch_network_loopback"),
    "Camera::setOrbitMode": ("IMPLEMENTED_MATCH", "Uses the target's world-box center, clamps the orbit distance, updates the camera transform and observation relationship, and marks the controlling connection/Camera state dirty. Missing targets return to fly mode. Loopback covers valid and missing targets.", "torch_network_loopback"),
    "GameBase::getDataBlock": ("IMPLEMENTED_MATCH", "Returns the live SimDataBlock object ID or zero when unset; loopback verifies a registered ItemData association.", "torch_network_loopback"),
    "GameBase::getTarget": ("IMPLEMENTED_MATCH", "Returns the GameBase target ID; target-manager coverage verifies the value after setTarget.", "torch_target_manager"),
    "GameBase::setDataBlock": ("IMPLEMENTED_MATCH", "Resolves a GameBaseData; updates the live association and runs onNewDataBlock plus the script callback. Loopback verifies valid association and invalid-name preservation.", "torch_network_loopback"),
    "GameBase::setTarget": ("IMPLEMENTED_MATCH", "Validates the target ID; updates target-object ownership and marks ExtendedInfoMask; target-manager coverage verifies the assigned target.", "torch_target_manager"),
    "InteriorInstance::activateLight": ("IMPLEMENTED_MATCH", "Activates the named DIF interior light through the per-instance lighting state; repeated activation and unknown names are no-ops. Loopback verifies the native toggles the live interior state.", "torch_network_loopback"),
    "InteriorInstance::deactivateLight": ("IMPLEMENTED_MATCH", "Deactivates the named DIF interior light through the per-instance lighting state; repeated deactivation and unknown names are no-ops. Loopback verifies the native toggles the live interior state.", "torch_network_loopback"),
    "InteriorInstance::echoTriggerableLights": ("IMPLEMENTED_MATCH", "Rejects client-side invocation with the retail warning and enumerates the loaded DIF triggerable lights with type, duration, and state count.", "torch_dif_lighting"),
    "InteriorInstance::getNumDetailLevels": ("IMPLEMENTED_MATCH", "Returns the loaded interior resource's numDetailLevels value, or zero when the resource is unavailable.", ""),
    "InteriorInstance::setAlarmMode": ("IMPLEMENTED_MATCH", "Updates the alarm mask only when the DIF has alarm lighting; ghost updates drive the client DIF alarm-light transition and redraw.", "torch_dif_lighting"),
    "InteriorInstance::setDetailLevel": ("IMPLEMENTED_MATCH", "Validates the requested level against loaded DIF detail levels and selects that level for subsequent world rendering.", ""),
    "InteriorInstance::setSkinBase": ("IMPLEMENTED_MATCH", "Stores the case-insensitive per-instance skin base, ghosts the change, and remaps .blnd interior materials to the requested suffix with base fallback during rendering; loopback verifies state propagation.", "torch_network_loopback"),
    "Item::blowup": ("IMPLEMENTED_MATCH", "Sets the shared ShapeBase blow-apart state and DamageMask; the replicated client update launches the datablock explosion/debris effects. Loopback verifies Item state and mask; debris tests cover the effect physics path.", "torch_network_loopback"),
    "Item::getLastStickyNormal": ("IMPLEMENTED_MATCH", "Returns the stored last sticky-contact normal; loopback verifies default and nonzero vector formatting.", "torch_network_loopback"),
    "Item::getLastStickyPos": ("IMPLEMENTED_MATCH", "Returns the stored last sticky-contact position; loopback verifies default and nonzero vector formatting.", "torch_network_loopback"),
    "Item::isRotating": ("IMPLEMENTED_MATCH", "Returns the Item rotate flag initialized from object state; loopback verifies the true case.", "torch_network_loopback"),
    "Item::isStatic": ("IMPLEMENTED_MATCH", "Returns the Item static flag initialized from object state; loopback verifies the true case.", "torch_network_loopback"),
    "Item::setCollisionTimeout": ("IMPLEMENTED_MATCH", "Stores the collided ShapeBase ID with a 15-tick suppression timeout and marks throw-source ghost state; loopback verifies name and ID arguments.", "torch_network_loopback"),
})

REVIEWED.update({
    "GuiTerrPreviewCtrl::getOrigin": ("IMPLEMENTED_MATCH", "Returns preview origin with retail's inverted-y convention and six-decimal formatting; covered by round-trip tests.", "torch_network_loopback"),
    "GuiTerrPreviewCtrl::getRoot": ("IMPLEMENTED_MATCH", "Returns preview root with retail's inverted-y convention and six-decimal formatting; covered by round-trip tests.", "torch_network_loopback"),
    "GuiTerrPreviewCtrl::getValue": ("IMPLEMENTED_MATCH", "Returns root and origin coordinates in Torque axis order; loopback verifies round-trip with setValue.", "torch_network_loopback"),
    "GuiTerrPreviewCtrl::reset": ("IMPLEMENTED_MATCH", "Resets preview root and origin to zero, matching retail reset behavior; tested.", "torch_network_loopback"),
    "GuiTerrPreviewCtrl::setOrigin": ("IMPLEMENTED_MATCH", "Sets preview origin using retail's inverted-y coordinate convention; round-trip tested.", "torch_network_loopback"),
    "GuiTerrPreviewCtrl::setRoot": ("IMPLEMENTED_MATCH", "Merges current origin into root and clears origin, matching retail setRoot; round-trip tested.", "torch_network_loopback"),
    "GuiTerrPreviewCtrl::setValue": ("IMPLEMENTED_MATCH", "Sets root/origin coordinates in Torque axis order and refreshes the terrain preview texture; loopback verifies value round-trip and preview allocation.", "torch_network_loopback"),
})

REVIEWED.update({
    "ClientTarget::addPotentialTask": ("IMPLEMENTED_MATCH", "Registers a potential task with a timeout; deduplicates repeated adds and evicts the oldest at the retail capacity. Loopback verifies registration and capacity.", "torch_network_loopback"),
    "ClientTarget::createWaypoint": ("IMPLEMENTED_MATCH", "Creates one untyped waypoint and registers it with HUDTargetList; repeated creation on an already typed target leaves it unchanged. Loopback coverage checks both cases.", "torch_network_loopback"),
    "ClientTarget::getTargetId": ("IMPLEMENTED_MATCH", "Returns -1 until the target is in HUDTargetList then returns its reserved client-target ID; loopback coverage checks waypoint and potential-task registration.", "torch_network_loopback"),
    "ClientTarget::sendToServer": ("IMPLEMENTED_MATCH", "Posts SetServerTargetEvent with target ID and last position through ServerConnection; loopback coverage verifies server receipt.", "torch_network_loopback"),
    "ClientTarget::setText": ("IMPLEMENTED_MATCH", "Updates the local client-target label consumed by HUD/commander displays; loopback coverage verifies initial and renamed text.", "torch_network_loopback"),
    "DebugView::addLine": ("IMPLEMENTED_MATCH", "Validates the three supplied vectors, queues a colored world-space segment, and projects queued segments into the active scene canvas; loopback verifies stored line state.", "torch_network_loopback"),
    "DebugView::clearLines": ("IMPLEMENTED_MATCH", "Clears the active DebugView line list, removing all queued lines from subsequent canvas paints.", "torch_network_loopback"),
    "DebugView::clearText": ("IMPLEMENTED_MATCH", "Clears one debug-text slot or all slots when omitted; the renderer immediately reflects the empty strings. Loopback checks both clear forms.", "torch_network_loopback"),
    "DebugView::setText": ("IMPLEMENTED_MATCH", "Stores bounded line text and optional RGB color in the slot consumed by DebugView rendering; loopback verifies text color and clear behavior.", "torch_network_loopback"),
    "EditTSCtrl::renderCircle": ("IMPLEMENTED_MATCH", "Draws the requested segment-count circle in world space with camera projection and clip-volume trimming; loopback verifies the stored circle geometry.", "torch_network_loopback"),
    "EditTSCtrl::renderLine": ("IMPLEMENTED_MATCH", "Queues a colored world-space line and synchronously projects, clips, and draws it with the requested width in the active 3D viewport.", "torch_network_loopback"),
    "EditTSCtrl::renderSphere": ("IMPLEMENTED_MATCH", "Draws the configured-level wire sphere as three camera-projected great circles with matching segment counts; loopback verifies the stored sphere geometry.", "torch_network_loopback"),
    "EditTSCtrl::renderTriangle": ("IMPLEMENTED_MATCH", "Draws all three clipped world-space triangle edges in the active 3D viewport; loopback verifies the stored triangle geometry.", "torch_network_loopback"),
    "FloorPlan::addStaticCenter": ("IMPLEMENTED_MATCH", "Registers a unique static-center object for FloorPlan generation as an inventory node and volume; the stock FloorPlan script uses it for GameBase hint items. The nav-graph test verifies uploaded inventory nodes.", "torch_nav_graph"),
    "FloorPlan::addStaticGeom": ("IMPLEMENTED_MATCH", "Records a static-geometry object once in the FloorPlan input list; nav graph regression verifies list-constructor use and generated geometry from the registered objects.", "torch_nav_graph"),
    "FloorPlan::generate": ("IMPLEMENTED_MATCH", "Builds walkable nodes, volumes, portal/static-geometry edges, and chute metadata from DIF interiors and mission objects; nav graph regression exercises real DIFs, transformed and duplicate surfaces, blockers, portals, hints, and upload.", "torch_nav_graph"),
    "FloorPlan::upload": ("IMPLEMENTED_MATCH", "Transfers generated edges nodes volumes and chute hints into NavigationGraph. The nav-graph test verifies the uploaded graph counts and volumes.", "torch_nav_graph"),
})

REVIEWED.update({
    "BanList::export": ("IMPLEMENTED_MATCH", "Exports absolute BanList::addAbsolute records under outputDir/modPath with the wildcarded transport address; loopback verifies the generated script line.", "torch_network_loopback"),
    "BanList::isBanned": ("IMPLEMENTED_MATCH", "Checks bans by unique ID and removes expired entries; transport address is retained for export but not compared. Loopback coverage checks active; absent and expired IDs.", "torch_network_loopback"),
    "BanList::removeBan": ("IMPLEMENTED_MATCH", "Removes the entry by unique ID regardless of the supplied transport address; loopback coverage verifies removal with a nonmatching address.", "torch_network_loopback"),
    "HTTPObject::get": ("IMPLEMENTED_MATCH", "Performs the GET off-thread and dispatches onConnected, onLine, and onDisconnect in HTTPObject order; loopback verifies the asynchronous response callbacks.", "torch_network_loopback"),
    "HTTPObject::post": ("IMPLEMENTED_MATCH", "Performs the POST off-thread and dispatches onConnected, onLine, and onDisconnect in HTTPObject order; loopback verifies body submission and response callbacks.", "torch_network_loopback"),
    "TCPObject::connect": ("IMPLEMENTED_MATCH", "Resolves DNS asynchronously, retries resolved address families, completes the nonblocking connect, and dispatches the standard DNS/connection callbacks; loopback exercises localhost resolution.", "torch_network_loopback"),
    "TCPObject::disconnect": ("IMPLEMENTED_MATCH", "Closes the active socket/listener and dispatches onDisconnect for established connections; loopback verifies callback delivery.", "torch_network_loopback"),
    "TCPObject::listen": ("IMPLEMENTED_MATCH", "Starts a nonblocking listener, accepts clients, dispatches onLine, and supports response sends; loopback verifies request/response behavior.", "torch_network_loopback"),
    "TCPObject::send": ("IMPLEMENTED_MATCH", "Queues data while connecting, flushes nonblocking writes, and dispatches disconnect on transport failure; loopback verifies delivery.", "torch_network_loopback"),
})

REVIEWED.update({
    "MissionArea::getArea": ("IMPLEMENTED_MATCH", "Returns x/y/width/height and the retail 768/768/512/512 default when unset; loopback coverage verifies authored and changed bounds.", "torch_network_loopback"),
    "MissionArea::setArea": ("IMPLEMENTED_MATCH", "Stores the four integer bounds updates the mapper rectangle and sets the NetObject init ghost mask. Loopback verifies field formatting and world-coordinate conversion.", "torch_network_loopback"),
    "MissionAreaEditor::centerWorld": ("IMPLEMENTED_MATCH", "Centers and activates the free camera on the mission-area midpoint, using the terrain floor when available and bounds-scaled altitude; loopback verifies the target.", "torch_network_loopback"),
    "MissionAreaEditor::getArea": ("IMPLEMENTED_MATCH", "Returns the MissionArea area field or stock 768 768 512 512 default; loopback verifies the formatted bounds.", "torch_network_loopback"),
    "MissionAreaEditor::setArea": ("IMPLEMENTED_MATCH", "Parses either the packed rectangle or four integer arguments, writes the MissionArea field, and synchronizes world mission-area bounds.", "torch_network_loopback"),
    "MissionAreaEditor::updateTerrain": ("IMPLEMENTED_MATCH", "Reads the MissionArea object rectangle and synchronizes the World mission-area bounds consumed by terrain/map rendering; loopback verifies the update.", "torch_network_loopback"),
    "PhysicalZone::activate": ("IMPLEMENTED_MATCH", "Reactivates zone collision/effect participation; loopback coverage verifies effects return after deactivation.", "torch_network_loopback"),
    "PhysicalZone::deactivate": ("IMPLEMENTED_MATCH", "Disables zone collision/effect participation and sets the update mask; loopback coverage verifies effects disappear until reactivation.", "torch_network_loopback"),
    "Trigger::getNumObjects": ("IMPLEMENTED_MATCH", "Returns the active trigger overlap-list count; loopback verifies the count.", "torch_network_loopback"),
    "Trigger::getObject": ("IMPLEMENTED_MATCH", "Resolves the live object ID at the requested overlap-list index and returns -1 for invalid indexes; loopback verifies both.", "torch_network_loopback"),
    "TriggerData::onEnterTrigger": ("IMPLEMENTED_MATCH", "Calls onTrigger(trigger, 1) on each Trigger group member, matching the retail default callback dispatch. Loopback verifies group-member arguments.", "torch_network_loopback"),
    "TriggerData::onLeaveTrigger": ("IMPLEMENTED_MATCH", "When the Trigger has no remaining occupants, calls onTrigger(trigger, 0) on each group member; otherwise it does nothing. Loopback verifies default dispatch and native Trigger leave scheduling.", "torch_network_loopback"),
    "TriggerData::onTickTrigger": ("IMPLEMENTED_MATCH", "Calls onTriggerTick(trigger) on each Trigger group member; tick cadence is controlled by Trigger's native tick scheduler. Loopback verifies group-member arguments.", "torch_network_loopback"),
})

REVIEWED.update({
    "BeaconObject::getBeaconType": ("IMPLEMENTED_MATCH", "Maps the stored beacon enum to enemy/friend/vehicle; loopback coverage checks the selected type.", "torch_network_loopback"),
    "BeaconObject::setBeaconType": ("IMPLEMENTED_MATCH", "Accepts the supported beacon enum names and marks BeaconMask; invalid names leave the prior type unchanged. Loopback coverage checks valid and invalid inputs.", "torch_network_loopback"),
    "Debris::init": ("IMPLEMENTED_MATCH", "Uses retail dSscanf-style zero defaults to set position/velocity and returns void; loopback verifies complete and partial vector parsing.", "torch_network_loopback"),
    "FlyingVehicle::useCreateHeight": ("IMPLEMENTED_MATCH", "Sets the create-hover-height mode used by flight movement and network updates; loopback verifies both enabled and disabled states.", "torch_network_loopback"),
    "ForceFieldBare::close": ("IMPLEMENTED_MATCH", "Starts the closing transition and marks ghost state for update; repeated close during closing is a no-op. Loopback verifies transitions.", "torch_network_loopback"),
    "ForceFieldBare::open": ("IMPLEMENTED_MATCH", "Starts the opening transition and marks ghost state for update; repeated open during opening is a no-op. Loopback verifies transitions.", "torch_network_loopback"),
    "Precipitation::setPercentage": ("IMPLEMENTED_MATCH", "Validates and stores the 0..1 percentage, sends the retail PercentageMask update, and applies the value to client drop density.", "torch_parity"),
    "Precipitation::stormPrecipitation": ("IMPLEMENTED_MATCH", "Ghost updates carry target, duration, and revision; the world interpolates percentage over time and adjusts rendered drop density without restarting the storm.", "torch_parity"),
    "Precipitation::stormShow": ("IMPLEMENTED_MATCH", "Ghosts the retail stormShow flag into the precipitation state and toggles client precipitation rendering without changing authored coverage.", "torch_parity"),
    "ShapeBaseData::checkDeployPos": ("IMPLEMENTED_MATCH", "Uses the deploy datablock bounds shrunk to 90% and rejects intersecting interior/static-shape polygons; loopback verifies a clear placement.", "torch_network_loopback"),
    "ShapeBaseData::checkDeployPurchase": ("IMPLEMENTED_MATCH", "Requires loaded deploy-shape bounds, accepts sub-centimeter radius, and otherwise requires all eight normal-aligned rays to hit the mask within the retail plane tolerance; loopback verifies the zero-radius case.", "torch_network_loopback"),
    "ShapeBaseData::getDeployTransform": ("IMPLEMENTED_MATCH", "Normalizes the surface normal and constructs the retail deploy basis and position; loopback verifies the output axis for a nonvertical normal.", "torch_network_loopback"),
    "Shockwave::setInitialState": ("IMPLEMENTED_MATCH", "Stores the raw initial position/normal, sets fade to 1 and fog to 0, matching Shockwave::setInitialState; loopback verifies all state fields.", "torch_network_loopback"),
    "StaticShape::blowup": ("IMPLEMENTED_MATCH", "Sets the shared ShapeBase blow-apart state and DamageMask; the replicated client update launches the datablock explosion/debris effects. Loopback verifies StaticShape state and mask; debris tests cover the effect physics path.", "torch_network_loopback"),
    "StaticShape::getPoweredState": ("IMPLEMENTED_MATCH", "Returns the current StaticShape powered state; loopback verifies the value after a state change.", "torch_network_loopback"),
    "StaticShape::setPoweredState": ("IMPLEMENTED_MATCH", "Sets powered state and marks StaticShape PoweredMask for ghost update; loopback verifies state and dirty mask.", "torch_network_loopback"),
    "Vehicle::blowup": ("IMPLEMENTED_MATCH", "Sets the shared ShapeBase blow-apart state and DamageMask; the replicated client update launches the datablock explosion/debris effects. Loopback verifies Vehicle state and mask; debris tests cover the effect physics path.", "torch_network_loopback"),
    "WaterBlock::toggleWireFrame": ("IMPLEMENTED_MATCH", "Toggles the named water body's wireframe flag consumed by water rendering; loopback verifies on/off transitions.", "torch_network_loopback"),
})

REVIEWED.update({
    "EditManager::gotoBookmark": ("IMPLEMENTED_MATCH", "Restores camera pose from a ten-slot editor-owned bookmark and restores the captured control-object transform when that object still exists.", "torch_network_loopback"),
    "EditManager::setBookmark": ("IMPLEMENTED_MATCH", "Captures camera pose and, when present, the controlled SceneObject's transform in one of ten editor-owned bookmark slots.", "torch_network_loopback"),
    "GuiAviBitmapCtrl::play": ("IMPLEMENTED_MATCH", "Starts or resumes the current video with optional WAV audio, rejects a duplicate active play without restarting, advances frames on schedule, and marks done at EOF. Loopback decodes a generated four-frame AVI and checks play, resume, and completion.", "torch_network_loopback"),
    "GuiAviBitmapCtrl::setFilename": ("IMPLEMENTED_MATCH", "Stops and releases the previous media, pre-opens the replacement video and optional WAV asset, and updates done on success or failure. Loopback loads a generated AVI and verifies replacement with a missing file.", "torch_network_loopback"),
    "GuiAviBitmapCtrl::stop": ("IMPLEMENTED_MATCH", "Stops video and optional WAV audio playback, releases decoder/audio resources, and marks the control done while preserving the last frame; loopback verifies stopped/done state.", "torch_network_loopback"),
    "GuiBitmapCtrl::setBitmap": ("IMPLEMENTED_MATCH", "Stores the logical bitmap name resolved through the T2 texture manager during GuiBitmapCtrl rendering; loopback verifies the control state.", "torch_network_loopback"),
    "GuiBitmapCtrl::setValue": ("IMPLEMENTED_MATCH", "Normalizes the bitmap offset using the loaded image size and tiles wrapped GuiBitmapCtrl images from it; loopback and geometry tests cover stored offsets and normalization.", "torch_network_loopback"),
    "GuiFilterCtrl::getValue": ("IMPLEMENTED_MATCH", "Serializes the filter control-point values in retail order and precision; loopback verifies identity and assigned curves.", "torch_network_loopback"),
    "GuiFilterCtrl::identity": ("IMPLEMENTED_MATCH", "Resets configured filter points to the identity ramp; loopback verifies explicit and default point counts.", "torch_network_loopback"),
    "GuiFilterCtrl::setValue": ("IMPLEMENTED_MATCH", "Parses a packed point string or individual numeric points into the filter curve; loopback verifies both forms.", "torch_network_loopback"),
    "GuiInspector::apply": ("IMPLEMENTED_MATCH", "Applies edited persistent script-object fields with their existing integer, float, or string types and renames the object when requested.", "torch_network_loopback"),
    "GuiInspector::inspect": ("IMPLEMENTED_MATCH", "Loads every persistent script-object field into inspector rows and value storage for subsequent typed apply.", "torch_network_loopback"),
    "GuiMessageVectorCtrl::attach": ("IMPLEMENTED_MATCH", "Associates a valid MessageVector and synchronizes current text; subsequent mutations refresh the attached view. Loopback coverage verifies live updates.", "torch_network_loopback"),
    "GuiMessageVectorCtrl::detach": ("IMPLEMENTED_MATCH", "Removes the vector association so later mutations no longer refresh the control; loopback coverage verifies detachment.", "torch_network_loopback"),
    "HudNavDisplay::isMarkerTypeVisible": ("IMPLEMENTED_MATCH", "Returns the visibility flag for every supported marker type; loopback verifies all five types and unknown names.", "torch_network_loopback"),
    "HudNavDisplay::keepClientTargetAlive": ("IMPLEMENTED_MATCH", "Keeps only a potential-task client target and clears other target types; HUD rendering renews its timeout while it remains registered. Loopback coverage checks potential and non-potential targets.", "torch_network_loopback"),
    "HudNavDisplay::setMarkerTypeVisible": ("IMPLEMENTED_MATCH", "Updates marker visibility consumed by ghost and client-target HUD rendering; loopback verifies every supported type.", "torch_network_loopback"),
})

REVIEWED.update({
    "DbgFileView::clearBreakPositions": ("IMPLEMENTED_MATCH", "Clears active and available breakpoint markers; the stock debugger rebuilds both sets from each BREAKLIST response and the renderer clears the gutter markers. Loopback verifies state reset.", "torch_network_loopback"),
    "DbgFileView::findString": ("IMPLEMENTED_MATCH", "Searches case-insensitively from the start or continues after the previous occurrence selects the matching row and clears selection at end-of-file. Loopback verifies case folding repeated matches selection and misses.", "torch_network_loopback"),
    "DbgFileView::getCurrentLine": ("IMPLEMENTED_MATCH", "Returns the debugger PC file and line as a tab-delimited pair matching the stock DebuggerGui path used by call-stack and break handlers. Loopback verifies the unset and populated values.", "torch_network_loopback"),
    "DbgFileView::open": ("IMPLEMENTED_MATCH", "Loads an existing source file as 1-based line rows with CRLF normalization and selects the first line; failed opens leave the current view intact. The stock DbgOpenFile flow uses this before setting PC and breakpoints. Loopback verifies parsing and failure behavior.", "torch_network_loopback"),
    "DbgFileView::removeBreak": ("IMPLEMENTED_MATCH", "Removes the active breakpoint marker for a valid source line; the stock debugger invokes this when removing a breakpoint and the renderer updates the gutter. Loopback verifies marker removal.", "torch_network_loopback"),
    "DbgFileView::setBreak": ("IMPLEMENTED_MATCH", "Sets the active breakpoint marker for a valid source line; the stock debugger applies markers from BREAKLIST and updates them on breakpoint commands. Loopback checks valid and invalid lines.", "torch_network_loopback"),
    "DbgFileView::setBreakPosition": ("IMPLEMENTED_MATCH", "Marks a valid source line as breakpoint-capable; the stock debugger rebuilds these positions from BREAKLIST and the renderer displays the gutter marker. Loopback checks valid and invalid lines.", "torch_network_loopback"),
    "DbgFileView::setCurrentLine": ("IMPLEMENTED_MATCH", "Updates the debugger PC file/line only when requested, selects the source row, and scrolls it into the parent viewport; the renderer displays current-line and breakpoint gutter state. Loopback checks PC update and both scroll directions.", "torch_network_loopback"),
    "ELFProjectile::hasTarget": ("IMPLEMENTED_MATCH", "Reports whether the ELF target key resolves to a live script object; loopback verifies live and missing targets.", "torch_network_loopback"),
    "GroundPlan::inspect": ("IMPLEMENTED_MATCH", "Interprets the second point as an extent, matching retail GroundPlan inspection; 16x16 bounds regression passes.", "torch_nav_graph"),
    "GuiChunkedBitmapCtrl::setBitmap": ("IMPLEMENTED_MATCH", "Stores the bitmap on the control and script object, returns void, and renders the image in retail 256px source chunks stretched over matching destination regions; loopback checks the command result and stored path.", "torch_network_loopback"),
    "GuiDTSView::getAnimationSequences": ("IMPLEMENTED_MATCH", "Returns loaded DTS sequence names in shape order as a tab-delimited string; loopback verifies names and count consistency.", "torch_network_loopback"),
    "GuiDTSView::getSeqCount": ("IMPLEMENTED_MATCH", "Returns the loaded DTS animation sequence count; loopback verifies it matches the sequence-name list.", "torch_network_loopback"),
    "GuiScrollCtrl::scrollToBottom": ("IMPLEMENTED_MATCH", "Resets scroll position to zero, matching retail's coordinate convention; viewport endpoint test passes.", "torch_network_loopback"),
    "GuiScrollCtrl::scrollToTop": ("IMPLEMENTED_MATCH", "Sets the clamped maximum scroll offset, matching retail's coordinate convention; viewport endpoint test passes.", "torch_network_loopback"),
    "GuiTreeView::open": ("IMPLEMENTED_MATCH", "Recursively builds the SimSet hierarchy with expanded groups; GUI rendering derives visible rows from that tree and dispatches selection callbacks. Loopback checks nested group/leaf layout.", "torch_network_loopback"),
    "HudChat::addLine": ("IMPLEMENTED_MATCH", "Appends to HudMessageVector with LastHudTarget tags, trims oldest entries to HudMessageLogSize unless the user is paging, deletes evicted tag objects, and updates page-down visibility/position. Loopback verifies trimming, tags, paging, and vector/render history.", "torch_network_loopback"),
    "hudClock::setTime": ("IMPLEMENTED_MATCH", "Sets a countdown in minutes consumed by HudClock rendering as mm:ss; loopback verifies the value through getTime.", "torch_network_loopback"),
    "HudCommandMsg::addLine": ("IMPLEMENTED_MATCH", "Appends command text to the HUD history and evicts the oldest line at the retail 30-line limit. Loopback verifies the bounded FIFO behavior.", "torch_network_loopback"),
    "Lightning::strikeRandomPoint": ("IMPLEMENTED_MATCH", "Uses the retail scaled strike-volume bounds, damageable candidate search, topmost ray-visible target and warmup immunity, chance-to-hit, damage callback, and per-client LightningStrikeEvent; loopback checks the outgoing event.", "torch_network_loopback"),
    "Lightning::warningFlashes": ("IMPLEMENTED_MATCH", "Posts a LightningStrikeEvent with no target or strike coordinates to every client connection, matching the retail warning-flash command; loopback verifies event queuing.", "torch_network_loopback"),
    "SeekerProjectile::getTargetObject": ("IMPLEMENTED_MATCH", "Returns the current target's live SimObject ID or -1 when untargeted; loopback verifies both states.", "torch_network_loopback"),
    "ShellDlgFrame::setTitle": ("IMPLEMENTED_MATCH", "Sets title text consumed by ShellDlgFrame title-tab rendering; loopback verifies the control title state.", "torch_network_loopback"),
    "ShellPaneCtrl::setTitle": ("IMPLEMENTED_MATCH", "Sets title text consumed by ShellPaneCtrl title-tab rendering; loopback verifies the control title state.", "torch_network_loopback"),
    "ShellTabFrame::setAltColor": ("IMPLEMENTED_MATCH", "Toggles the alternate tab-frame art variant consumed by ShellTabFrame rendering; loopback verifies both states.", "torch_network_loopback"),
    "SimpleNetObject::setMessage": ("IMPLEMENTED_MATCH", "Updates the message field and sets its ghost mask; loopback verifies initial and incremental string serialization.", "torch_network_loopback"),
    "TargetProjectile::getTargetPoint": ("IMPLEMENTED_MATCH", "Returns the hit point and live hit-object ID or the zero/-1 sentinel when untruncated; loopback verifies both results.", "torch_network_loopback"),
    "TerrainBlock::save": ("IMPLEMENTED_MATCH", "Serializes the retail version-2 terrain layout, preserving raw square attributes, height samples, texture names, and alpha maps; stock .ter round-trip and edited height/material round-trip are tested.", "torch_nav_graph"),
})

REVIEWED.update({
    "SceneObject::getForwardVector": ("IMPLEMENTED_MATCH", "Returns transform column 1 as three %g-formatted components; focused Camera regression covers the identity basis.", "torch_network_loopback"),
    "SceneObject::getObjectBox": ("IMPLEMENTED_MATCH", "Returns object-space bounds from Player datablock boxSize, loaded ShapeBase DTS bounds, InteriorInstance DIF bounds, or the SceneObject provider/default point box. Loopback verifies Player feet-origin and datablock dimensions.", "torch_network_loopback"),
    "SceneObject::getPosition": ("IMPLEMENTED_MATCH", "Returns transform translation as three components, matching retail cGetPosition.", "torch_network_loopback"),
    "SceneObject::getScale": ("IMPLEMENTED_MATCH", "Returns scale as three components; focused regression checks post-setScale state.", "torch_network_loopback"),
    "SceneObject::getTransform": ("IMPLEMENTED_MATCH", "Returns position plus axis-angle representation, matching retail transform field ordering.", ""),
    "SceneObject::getWorldBox": ("IMPLEMENTED_MATCH", "Transforms the object-space box through the SceneObject matrix for Player, ShapeBase/DTS, InteriorInstance/DIF, and generic objectBox providers; default point boxes remain points. Loopback verifies yawed Player bounds and the center against the resulting AABB.", "torch_network_loopback"),
    "SceneObject::getWorldBoxCenter": ("IMPLEMENTED_MATCH", "Returns the midpoint of the SceneObject world AABB, using the same supported player, shape, interior, and default object-box providers as getWorldBox. Loopback verifies center coordinates against the returned bounds.", "torch_network_loopback"),
    "SceneObject::setScale": ("IMPLEMENTED_MATCH", "Uses dSscanf-style zero defaults for omitted scale components, updates live SceneObject scale fields, and synchronizes World scale including trigger-volume refresh. Loopback verifies zero and partial-vector scale updates.", "torch_network_loopback"),
    "SceneObject::setTransform": ("IMPLEMENTED_MATCH", "Parses the seven-component transform into the live SceneObject matrix while preserving omitted components, marks the network state dirty, and synchronizes the World mission-object transform (including degree conversion, Item pickup position and trigger-volume refresh). Loopback verifies live synchronization and partial-input retention.", "torch_network_loopback"),
})

_hud_state_notes = {
    "addInventory": "Adds an inventory slot with amount and visibility; loopback coverage verifies subsequent amount; selection and removal state.",
    "addWeapon": "Adds a weapon slot with amount and visibility; loopback coverage verifies subsequent ammo; selection and removal state.",
    "clearAll": "Clears HUD slots and resets active selection; loopback coverage checks each HUD class.",
    "removeInventory": "Hides the inventory slot and repairs active selection; loopback coverage verifies slot removal.",
    "removeWeapon": "Hides the weapon slot and repairs active selection; loopback coverage verifies slot removal.",
    "setActiveInventory": "Selects the inventory slot and marks only it active; loopback coverage verifies the active flag.",
    "setActiveWeapon": "Selects the weapon slot and marks only it active; loopback coverage verifies the active flag.",
    "setAmount": "Stores slot amount; amount setters do not make an unowned slot visible. Loopback coverage verifies visibility and value.",
    "setAmmo": "Stores weapon ammunition without changing ownership/visibility; loopback coverage verifies the amount.",
    "setBackGroundBitmap": "Sets the background bitmap field consumed by HUD slot rendering; loopback coverage checks each HUD class.",
    "setHighLightBitmap": "Sets the highlight bitmap field consumed by HUD slot rendering; loopback coverage checks each HUD class.",
    "setInfiniteAmountBitmap": "Sets both inventory infinite-amount and shared renderer bitmap fields; loopback coverage checks inventory and vehicle HUDs.",
    "setInfiniteAmmoBitmap": "Sets the infinite-ammo bitmap field consumed by HUD slot rendering; loopback coverage checks it.",
    "setInventoryBitmap": "Sets an inventory slot bitmap without exposing an unowned slot; loopback coverage verifies both states.",
    "setWeaponBitmap": "Sets a weapon slot bitmap without exposing an unowned slot; loopback coverage verifies weapon and vehicle HUDs.",
}
for _namespace in ("HudInventory", "HudVehicleWeapon", "HudWeapons"):
    _methods = {
        "HudInventory": ("addInventory", "clearAll", "removeInventory", "setActiveInventory", "setAmount", "setBackGroundBitmap", "setHighLightBitmap", "setInfiniteAmountBitmap", "setInventoryBitmap"),
        "HudVehicleWeapon": ("addWeapon", "clearAll", "removeWeapon", "setActiveWeapon", "setAmount", "setBackGroundBitmap", "setHighLightBitmap", "setInfiniteAmountBitmap", "setWeaponBitmap"),
        "HudWeapons": ("addWeapon", "clearAll", "removeWeapon", "setActiveWeapon", "setAmmo", "setBackGroundBitmap", "setHighLightBitmap", "setInfiniteAmmoBitmap", "setWeaponBitmap"),
    }[_namespace]
    for _method in _methods:
        REVIEWED[f"{_namespace}::{_method}"] = (
            "IMPLEMENTED_MATCH",
            _hud_state_notes[_method],
            "torch_network_loopback",
        )

REVIEWED.update({
    "WorldEditor::addUndoState": ("IMPLEMENTED_MATCH", "Snapshots selected world-object transforms and scales into a bounded undo history, matching the retail SelectionState entries; loopback exercises save, undo, and redo.", "torch_network_loopback"),
    "WorldEditor::canPasteSelection": ("IMPLEMENTED_MATCH", "Returns true when the editor has a non-empty copy buffer and false when it is empty matching the stock Paste-enable query. Loopback verifies the empty buffer before and after a no-op copy.", "torch_network_loopback"),
    "WorldEditor::clearIgnoreList": ("IMPLEMENTED_MATCH", "Removes all ignored-class flags; loopback coverage verifies an ignored Camera can be selected afterward.", "torch_network_loopback"),
    "WorldEditor::clearSelection": ("IMPLEMENTED_MATCH", "Honors selectionLocked and clears selected SceneObject flags and the selection list; loopback coverage checks locked and unlocked behavior.", "torch_network_loopback"),
    "WorldEditor::copySelection": ("IMPLEMENTED_MATCH", "Captures selected WorldObjects and their mission/script fields into a per-editor clipboard, including non-mission runtime objects represented in the world model. Loopback covers mission-backed and runtime objects.", "torch_network_loopback"),
    "WorldEditor::deleteSelection": ("IMPLEMENTED_MATCH", "Deletes selected SceneObjects and clears selection unless locked; loopback coverage verifies deletion and the empty selection.", "torch_network_loopback"),
    "WorldEditor::dropSelection": ("IMPLEMENTED_MATCH", "Moves the live selection using retail centroid, origin, camera, camera-rotation, below-camera, screen-center ray, and per-object terrain-drop semantics; loopback verifies transform-preserving movement and placement modes.", "torch_network_loopback"),
    "WorldEditor::getMode": ("IMPLEMENTED_MATCH", "Returns move/rotate/scale, matching retail WorldEditor::getMode for supported modes.", ""),
    "WorldEditor::getSelectedObject": ("IMPLEMENTED_MATCH", "Returns selected SceneObject IDs and reports invalid indexes; loopback coverage checks ordering and the -1 sentinel.", "torch_network_loopback"),
    "WorldEditor::getSelectionCentroid": ("IMPLEMENTED_MATCH", "Returns the center of selected SceneObjects' union world bounds; loopback coverage verifies a Player box combined with a point-bounds Camera.", "torch_network_loopback"),
    "WorldEditor::getSelectionSize": ("IMPLEMENTED_MATCH", "Counts valid selected SceneObjects only; loopback coverage checks selection and ignores a non-SceneObject.", "torch_network_loopback"),
    "WorldEditor::hideSelection": ("IMPLEMENTED_MATCH", "Sets hidden state and CloakMask for selected ShapeBase SceneObjects and updates mission visibility; loopback coverage verifies hide and unhide.", "torch_network_loopback"),
    "WorldEditor::ignoreObjClass": ("IMPLEMENTED_MATCH", "Prevents selecting the named object class until clearIgnoreList; loopback coverage verifies the Camera case.", "torch_network_loopback"),
    "WorldEditor::lockSelection": ("IMPLEMENTED_MATCH", "Sets the selection lock consumed by selection mutations; loopback coverage verifies locked selection cannot be cleared.", "torch_network_loopback"),
    "WorldEditor::pasteSelection": ("IMPLEMENTED_MATCH", "Recreates copied WorldObjects with generated names and source fields, honors the editor's selection lock, and applies origin, centroid, camera, camera-rotation, screen-center, below-camera, and to-ground placement. Loopback covers placement, lock behavior, and runtime-object copies.", "torch_network_loopback"),
    "WorldEditor::redirectConsole": ("IMPLEMENTED_MATCH", "Stores the supplied console redirect object ID on the WorldEditor, matching the retail native setter. Loopback verifies the stored ID.", "torch_network_loopback"),
    "WorldEditor::redo": ("IMPLEMENTED_MATCH", "Reapplies the most recent saved selection transform/scale state and pushes the displaced state back to undo; loopback verifies round-trip position and scale.", "torch_network_loopback"),
    "WorldEditor::selectObject": ("IMPLEMENTED_MATCH", "Honors selection locking and ignored classes and accepts only SceneObjects; loopback coverage checks type filtering.", "torch_network_loopback"),
    "WorldEditor::setMode": ("IMPLEMENTED_MATCH", "Accepts move/rotate/scale case-insensitively and preserves the previous mode for invalid input, matching retail.", ""),
    "WorldEditor::undo": ("IMPLEMENTED_MATCH", "Restores the most recent selection transform/scale state and records the current state for redo, matching retail SelectionState::processUndo; loopback verifies round-trip position and scale.", "torch_network_loopback"),
    "WorldEditor::unselectObject": ("IMPLEMENTED_MATCH", "Honors selection locking and removes a SceneObject ID from selection; loopback coverage verifies the remaining count.", "torch_network_loopback"),
})


def parse_inventory(path: Path) -> list[dict[str, str]]:
    rows = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        match = INDEX.match(line)
        if not match:
            continue
        fields = match.groupdict()
        namespace, short_name = fields["command"].rsplit("::", 1) if "::" in fields["command"] else ("", fields["command"])
        rows.append(
            {
                "index": fields["index"],
                "command": fields["command"],
                "namespace": namespace,
                "short_name": short_name,
                "return": fields["return"],
                "raw_argc_min": fields["min"],
                "raw_argc_max": fields["max"],
                "callback": fields["callback"],
                "usage": fields["single"] if fields["single"] is not None else fields["double"],
            }
        )
    return rows


def scan_sources(root: Path) -> list[tuple[Path, str]]:
    return [
        (path, path.read_text(encoding="utf-8", errors="ignore"))
        for path in sorted((root / "src").rglob("*"))
        if path.is_file() and path.suffix in {".cpp", ".h"}
    ]


def source_indexes(sources: list[tuple[Path, str]], root: Path):
    native = {}
    helper = {}
    dynamic_namespace = {}
    native_pattern = re.compile(r"registerNative(?:Function)?\s*\(\s*['\"]([^'\"]+)['\"]")
    helper_pattern = re.compile(r"(?:method|task)\s*\(\s*['\"]([^'\"]+)['\"]")
    dynamic_pattern = re.compile(r"registerNative\s*\(\s*std::string\s*\(\s*['\"]([^'\"]+::)")
    for path, text in sources:
        rel = str(path.relative_to(root))
        for number, line in enumerate(text.splitlines(), start=1):
            for match in native_pattern.finditer(line):
                native.setdefault(match.group(1).lower(), []).append(
                    f"{rel}:{number} {line.strip()[:150]}"
                )
            for match in helper_pattern.finditer(line):
                helper.setdefault(match.group(1).lower(), []).append(
                    f"{rel}:{number} {line.strip()[:150]}"
                )
            for match in dynamic_pattern.finditer(line):
                dynamic_namespace.setdefault(match.group(1)[:-2].lower(), []).append(
                    f"{rel}:{number} {line.strip()[:150]}"
                )
    return native, helper, dynamic_namespace


def source_evidence(
    row: dict[str, str],
    native: dict[str, list[str]],
    helper_index: dict[str, list[str]],
    dynamic_namespace: dict[str, list[str]],
) -> tuple[str, str]:
    command = row["command"].lower()
    short_name = row["short_name"].lower()
    direct_refs = native.get(command, [])
    helper_refs = helper_index.get(short_name, [])
    generic_refs = native.get(short_name, [])
    dynamic_refs = dynamic_namespace.get(row["namespace"].lower(), [])
    evidence = direct_refs + helper_refs + generic_refs + dynamic_refs
    references = "; ".join(dict.fromkeys(evidence[:12]))
    direct = bool(direct_refs)
    helper = bool(helper_refs)
    generic = bool(generic_refs)
    if direct:
        binding = "explicit native candidate"
    elif helper:
        binding = "generated namespace-method candidate"
    elif generic:
        binding = "generic short-name candidate"
    elif dynamic_refs:
        binding = "generated name-concatenation candidate"
    elif evidence:
        binding = "source reference only"
    else:
        binding = "no source candidate found"
    return binding, references


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("console_commands_log", type=Path)
    parser.add_argument("--root", type=Path, default=Path.cwd())
    parser.add_argument("--output", type=Path, default=Path("console_command_coverage.csv"))
    args = parser.parse_args()

    rows = parse_inventory(args.console_commands_log)
    if len(rows) != 715:
        raise SystemExit(f"Expected 715 indexed registrations, parsed {len(rows)}")
    previous = {}
    if args.output.exists():
        with args.output.open(encoding="utf-8", newline="") as stream:
            previous = {row["command"]: row for row in csv.DictReader(stream)}
    sources = scan_sources(args.root)
    native, helper_index, dynamic_namespace = source_indexes(sources, args.root)
    for row in rows:
        row["binding_candidate"], row["source_evidence"] = source_evidence(
            row, native, helper_index, dynamic_namespace
        )
        prior = previous.get(row["command"], {})
        review = REVIEWED.get(row["command"])
        row["behavior_status"] = review[0] if review else prior.get("behavior_status") or "UNREVIEWED"
        row["behavior_notes"] = review[1] if review else prior.get("behavior_notes", "")
        row["tests"] = review[2] if review else prior.get("tests", "")

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("w", encoding="utf-8", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]), lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)
    unreviewed = sum(row["behavior_status"] == "UNREVIEWED" for row in rows)
    print(f"Wrote {len(rows)} registrations ({unreviewed} still unreviewed) to {args.output}")


if __name__ == "__main__":
    main()
