#pragma once

#include "app/organicmaps/sdk/core/jni_helper.hpp"

jobject GetRouteRecommendationTypeByOrdinal(JNIEnv * env, size_t ordinal)
{
  static jobject recommendations[2] = {nullptr, nullptr};
  ASSERT_LESS(ordinal, 2, (ordinal));
  if (recommendations[ordinal])
    return recommendations[ordinal];

  // Find the RouteRecommendationType class
  jclass routeRecommendationTypeClass = env->FindClass("app/organicmaps/sdk/routing/RouteRecommendationType");
  ASSERT(routeRecommendationTypeClass, ());

  // Get the values() method of RouteRecommendationType
  jmethodID valuesMethod = env->GetStaticMethodID(routeRecommendationTypeClass, "values",
                                                  "()[Lapp/organicmaps/sdk/routing/RouteRecommendationType;");
  ASSERT(valuesMethod, ());

  // Call values() to get all enum constants
  jobjectArray enumConstants = (jobjectArray)env->CallStaticObjectMethod(routeRecommendationTypeClass, valuesMethod);
  ASSERT(enumConstants, ());

  recommendations[ordinal] = env->NewGlobalRef(env->GetObjectArrayElement(enumConstants, ordinal));
  ASSERT(recommendations[ordinal], ());

  return recommendations[ordinal];
}

jobject GetRouteRecommendationType(JNIEnv * env, RoutingManager::Recommendation recommendation)
{
  switch (recommendation)
  {
  case RoutingManager::Recommendation::RebuildAfterPointsLoading:
    return GetRouteRecommendationTypeByOrdinal(env, 0);
  case RoutingManager::Recommendation::FasterRouteAvailable: return GetRouteRecommendationTypeByOrdinal(env, 1);
  default: ASSERT_FAIL("Unknown recommendation type");
  }
}
