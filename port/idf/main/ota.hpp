#pragma once

namespace Espfc {
class Model;
}

namespace Orion {
bool startOta();
void enterOtaMaintenanceIfRequested();
void pollOtaPrepare(const Espfc::Model& model);
void verifyOtaBoot(bool controllerReady, bool serverReady);
void setCliModel(Espfc::Model* model);
}
