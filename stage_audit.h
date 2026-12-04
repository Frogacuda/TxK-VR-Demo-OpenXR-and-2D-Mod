#pragma once

// Returns the capture filename after a diagnostic update, or nullptr to skip.
const wchar_t* auditStageFrame(unsigned frame);
void finishStageAudit(unsigned frame);
unsigned transitionGateFrame();
void auditPresentedTick(bool renderOnly);
