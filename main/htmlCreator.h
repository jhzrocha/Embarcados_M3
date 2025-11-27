// main/htmlCreator.h
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Gera a página HTML com os valores atuais de temperatura e pH
const char* getHTMLPage(float tempAtual, float phAtual, float phConfig, float tempConfig);

#ifdef __cplusplus
}
#endif
