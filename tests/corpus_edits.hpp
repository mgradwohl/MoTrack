#pragma once

#include "model/tracker_document.hpp"
#include "track_edits.hpp"

#include <QString>
#include <QStringList>

#include <cstddef>

/// The edits that `motrack_corpus_probe` applies to the corpus cases, as a user makes them in MoTrack, for its export
/// commands and for `--native-save`. tools/corpus.py states what each of them has to give, independently of this code.
namespace motrack::test
{

/// Every edit by name, without "unedited". `corpus.py native-check` fails if it does not run one of them.
[[nodiscard]] const QStringList& corpusEdits();

/// Applies an edit through the history of the live document `project`. Throws ProjectError if the document is not the one
/// that the edit is for, if an edit is refused, or if undo and redo on the way do not restore what was there.
/// `member`: which experiment of the archive this is. Only the edits of a whole archive look at it.
void applyCorpusEdit(model::TrackerDocument& project, TrackEdits& edits, const QString& edit, std::size_t member = 0);

} // namespace motrack::test
