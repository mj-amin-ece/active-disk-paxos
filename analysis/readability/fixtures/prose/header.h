#pragma once

/*
 * A fixture of the prose check: every tell once, every look-alike once. The line numbers matter to the tests.
 */

/** The loop -- the first that ran -- owns the thread. */
void dash_as_punctuation();

/** Pass the flag --execute-replicas to the program; `a -- b` is code, not a dash. */
void flags_and_code_spans_are_not_dashes();

/** Added in phase 4 under R179 (parity 3, part B's phase 2; offload readiness; F-10.6; I-2; X-3; G7; R5). */
/** The index, not the object, as the cleanup spec asks; the VM showed it at milestone 1. */
/** The offload plane and a milestone of a campaign are not history. */
/** The split would divide by zero, as the phase-3 review found. */
/** A two-phase protocol and the first phase of a handshake are not history. */
void history_references();

/** This sentence has far more than thirty words in it because it keeps going on and on about the loop and the backend and the frame and the slot and the arena and the timer and the quorum without a stop. */
void a_long_sentence();

/**
 * Posts a read of the peer's word.
 * \param peer the peer whose word is read, one of the cluster's positions, never this node's own position
 * \return the word as the peer holds it
 * \throws `EnvironmentError` (`peer-unreachable`) when the peer is marked unreachable
 */
int parameter_lines_are_sentences();

/** The slot (the batch's (the register's) timer) is stopped. */
void nested_parentheses();

/** The slot's timer's batch's register is read. */
void three_possessives();

/** Reads a word. \throws EnvironmentError(PeerUnreachable) when the peer is gone. */
void throws_in_another_form();

/// A run of three
/// triple-slash lines
/// is refused.
void triple_slash_run();

enum class Code {
  First,  ///< an enumerator's trailing doc is read -- with its dash.
  Second,  ///< a plain one.
};

/** See `engine.cpp` and `options.backend`: a code span with a period is one word, and this sentence stays short. */
void code_spans_with_periods();

/** The dash in a string literal is not read: */
const char *not_a_comment = "a -- b";

/**
 * A doc block with a list and a code example:
 * - the first item of the list with a dozen words in it and no stop
 * - the second item of the list with a dozen words in it and no stop
 * - the third item of the list with a dozen words in it and no stop
 * - 16 bytes: an item that starts with a number, with a dozen words in it
 * \code{.cpp}
 * auto e = Expression("{} == {}", &Packet::field);  // ((nested) (parentheses)) in code
 * \endcode
 */
void bullets_and_code();
