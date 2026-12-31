#include <jni.h>

#include "policy.hpp"
extern "C" JNIEXPORT jbyteArray JNICALL
Java_ru_aniparser_core_Policy_evaluate(JNIEnv* env, jobject, jbyteArray bytes) {
  try {
    std::string input(env->GetArrayLength(bytes), '\0');
    env->GetByteArrayRegion(bytes, 0, input.size(),
                            reinterpret_cast<jbyte*>(input.data()));
    if (env->ExceptionCheck()) return nullptr;
    auto output = aniparser::decide(nlohmann::json::parse(input)).dump();
    auto result = env->NewByteArray(output.size());
    if (result)
      env->SetByteArrayRegion(result, 0, output.size(),
                              reinterpret_cast<const jbyte*>(output.data()));
    return result;
  } catch (...) {
    env->ThrowNew(env->FindClass("java/lang/IllegalArgumentException"),
                  "Invalid Core policy request");
    return nullptr;
  }
}
