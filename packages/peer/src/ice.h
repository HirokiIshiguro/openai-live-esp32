#ifndef ICE_H_
#define ICE_H_

#include <stdlib.h>
#include <time.h>

#include "address.h"
#include "stun.h"

#define ICE_UFRAG_LENGTH 256
#define ICE_UPWD_LENGTH 256

typedef enum IceCandidateState {

  ICE_CANDIDATE_STATE_FROZEN,
  ICE_CANDIDATE_STATE_WAITING,
  ICE_CANDIDATE_STATE_INPROGRESS,
  ICE_CANDIDATE_STATE_SUCCEEDED,
  ICE_CANDIDATE_STATE_FAILED,

} IceCandidateState;

typedef enum IceCandidateType {

  ICE_CANDIDATE_TYPE_HOST,
  ICE_CANDIDATE_TYPE_SRFLX,
  ICE_CANDIDATE_TYPE_PRFLX,
  ICE_CANDIDATE_TYPE_RELAY,

} IceCandidateType;

typedef struct IceCandidate IceCandidate;

struct IceCandidate {
  char foundation[32 + 1];
  int component;
  uint32_t priority;
  char transport[32 + 1];
  IceCandidateType type;
  IceCandidateState state;
  Address addr;
  Address raddr;
};

typedef struct IceCandidatePair IceCandidatePair;

struct IceCandidatePair {
  IceCandidateState state;
  IceCandidate *local;
  IceCandidate *remote;
  /* Binding requests sent on this pair and the authenticated responses to
     them, for the log of a failure (agent_describe). */
  uint16_t requests, responses;
  uint64_t priority;
};

void ice_candidate_create(IceCandidate *ice_candidate, int foundation,
                          IceCandidateType type, Address *addr);

void ice_candidate_to_description(IceCandidate *candidate, char *description,
                                  int length);

/* ASCII DNS name only; validation never performs a lookup. */
int ice_hostname_valid(const char *name);

/* 0: usable IPv4/UDP component 1; 1: valid but unsupported; -1: malformed.
 * Only the first case initializes candidate. No DNS lookup is performed. */
int ice_candidate_from_description(IceCandidate *candidate, char *description,
                                   char *end);

int ice_candidate_get_local_address(IceCandidate *candidate, Address *address);

#endif // ICE_H_
