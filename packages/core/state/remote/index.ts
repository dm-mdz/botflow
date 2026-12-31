/**
 * Remote desk domain state barrel: 6412 policy read-only queries, 6436-6440 takeover sessions, and emergency kill.
 * Dependency boundary: L0 transport, protocol types, and state/shared only.
 */
export * from './mobile_takeover_reducer';
export * from './remote_media_lifecycle';
