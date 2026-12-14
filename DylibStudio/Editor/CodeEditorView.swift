import SwiftUI
import UIKit
import DylibStudioCore

/// The native code editor: a UITextView with a line-number gutter, syntax
/// highlighting, bracket matching, auto-indent, find & replace and a
/// completion bar fed by the file's own identifiers and the language's
/// keywords. Build errors can jump straight to a location in it.
struct CodeEditorView: View {
    @Environment(AppModel.self) private var model
    let projectID: UUID
    let fileID: UUID

    @State private var findText = ""
    @State private var replaceText = ""
    @State private var showsFind = false

    private var project: Project? { model.projects.first { $0.id == projectID } }
    private var file: ProjectFile? { project?.files.first { $0.id == fileID } }

    var body: some View {
        VStack(spacing: 0) {
            if showsFind {
                findBar
                Divider()
            }
            CodeEditorRepresentable(
                projectID: projectID,
                fileID: fileID,
                findText: findText,
                replaceText: replaceText
            )
            .id(fileID)
        }
        .navigationTitle(file?.name ?? "Editor")
        .navigationBarTitleDisplayMode(.inline)
        .toolbar {
            ToolbarItemGroup(placement: .topBarTrailing) {
                Button {
                    withAnimation(.easeInOut(duration: 0.2)) { showsFind.toggle() }
                } label: {
                    Image(systemName: showsFind ? "text.magnifyingglass" : "magnifyingglass")
                }
            }
        }
        .onReceive(NotificationCenter.default.publisher(for: .dylibStudioFocusEditor)) { note in
            guard let noteProject = note.userInfo?["projectID"] as? UUID,
                let noteFile = note.userInfo?["fileID"] as? UUID,
                noteProject == projectID, noteFile == fileID
            else { return }
            let line = note.userInfo?["line"] as? Int ?? 1
            NotificationCenter.default.post(
                name: .dylibStudioEditorGoToLine, object: nil,
                userInfo: ["line": line])
        }
    }

    private var findBar: some View {
        VStack(spacing: 8) {
            HStack(spacing: 8) {
                Image(systemName: "magnifyingglass").foregroundStyle(.secondary)
                TextField("Find", text: $findText)
                    .textFieldStyle(.plain)
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                Button("Next") {
                    NotificationCenter.default.post(
                        name: .dylibStudioEditorFindNext, object: nil,
                        userInfo: ["text": findText])
                }
                .font(.caption.weight(.semibold))
                .disabled(findText.isEmpty)
            }
            HStack(spacing: 8) {
                Image(systemName: "arrow.triangle.swap").foregroundStyle(.secondary)
                TextField("Replace with", text: $replaceText)
                    .textFieldStyle(.plain)
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                Button("Replace") {
                    NotificationCenter.default.post(
                        name: .dylibStudioEditorReplace, object: nil,
                        userInfo: ["text": findText, "replacement": replaceText, "all": false])
                }
                .font(.caption.weight(.semibold))
                .disabled(findText.isEmpty)
                Button("All") {
                    NotificationCenter.default.post(
                        name: .dylibStudioEditorReplace, object: nil,
                        userInfo: ["text": findText, "replacement": replaceText, "all": true])
                }
                .font(.caption.weight(.semibold))
                .disabled(findText.isEmpty)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .background(.thinMaterial)
    }
}

extension Notification.Name {
    static let dylibStudioFocusEditor = Notification.Name("dylibstudio.focus-editor")
    static let dylibStudioEditorGoToLine = Notification.Name("dylibstudio.editor-goto-line")
    static let dylibStudioEditorFindNext = Notification.Name("dylibstudio.editor-find-next")
    static let dylibStudioEditorReplace = Notification.Name("dylibstudio.editor-replace")
}

// MARK: - UIKit side

struct CodeEditorRepresentable: UIViewRepresentable {
    @Environment(AppModel.self) private var model
    let projectID: UUID
    let fileID: UUID
    let findText: String
    let replaceText: String

    func makeCoordinator() -> Coordinator {
        Coordinator(model: model, projectID: projectID, fileID: fileID)
    }

    func makeUIView(context: Context) -> CodeHostView {
        let host = CodeHostView()
        host.textView.delegate = context.coordinator
        host.textView.font = Theme.codeFont
        host.textView.autocorrectionType = .no
        host.textView.autocapitalizationType = .none
        host.textView.smartQuotesType = .no
        host.textView.smartDashesType = .no
        host.textView.smartInsertDeleteType = .no
        host.textView.keyboardType = .asciiCapable
        host.textView.backgroundColor = .clear
        host.textView.alwaysBounceVertical = true
        host.textView.textContainerInset = UIEdgeInsets(top: 10, left: 6, bottom: 240, right: 8)
        host.textView.inputAccessoryView = context.coordinator.completionBar
        host.gutter.sync(with: host.textView)

        context.coordinator.host = host
        context.coordinator.loadInitialText()
        return host
    }

    func updateUIView(_ host: CodeHostView, context: Context) {
        context.coordinator.model = model
        // Keep the text view in step when the file changes elsewhere.
        if let file = context.coordinator.currentFile(), host.textView.text != file.contents,
            !context.coordinator.isEditing
        {
            context.coordinator.suppressWriteback = true
            host.textView.text = file.contents
            context.coordinator.rehighlight()
            context.coordinator.suppressWriteback = false
        }
    }

    @MainActor
    final class Coordinator: NSObject, UITextViewDelegate {
        var model: AppModel
        let projectID: UUID
        let fileID: UUID
        weak var host: CodeHostView?

        var isEditing = false
        var suppressWriteback = false

        private var highlighter: SyntaxHighlighter
        private var observers: [NSObjectProtocol] = []

        /// Completion candidates shown in the accessory bar.
        private var candidates: [String] = []
        let completionBar = CompletionBar()

        init(model: AppModel, projectID: UUID, fileID: UUID) {
            self.model = model
            self.projectID = projectID
            self.fileID = fileID
            self.highlighter = SyntaxHighlighter(language: .c)
            super.init()
            if let project = model.projects.first(where: { $0.id == projectID }) {
                highlighter = SyntaxHighlighter(language: project.language)
            }
            completionBar.onPick = { [weak self] word in
                self?.insert(word)
            }
            let center = NotificationCenter.default
            observers.append(
                center.addObserver(forName: .dylibStudioEditorGoToLine, object: nil, queue: .main) {
                    [weak self] note in
                    self?.goToLine(note.userInfo?["line"] as? Int ?? 1)
                })
            observers.append(
                center.addObserver(forName: .dylibStudioEditorFindNext, object: nil, queue: .main) {
                    [weak self] note in
                    self?.findNext(note.userInfo?["text"] as? String ?? "")
                })
            observers.append(
                center.addObserver(forName: .dylibStudioEditorReplace, object: nil, queue: .main) {
                    [weak self] note in
                    self?.replace(
                        note.userInfo?["text"] as? String ?? "",
                        note.userInfo?["replacement"] as? String ?? "",
                        all: note.userInfo?["all"] as? Bool ?? false)
                })
        }

        deinit {
            for observer in observers {
                NotificationCenter.default.removeObserver(observer)
            }
        }

        func currentProject() -> Project? {
            model.projects.first { $0.id == projectID }
        }

        func currentFile() -> ProjectFile? {
            currentProject()?.files.first { $0.id == fileID }
        }

        func loadInitialText() {
            guard let file = currentFile(), let host else { return }
            host.textView.text = file.contents
            rehighlight()
        }

        // MARK: Editing

        func textViewDidChange(_ textView: UITextView) {
            isEditing = true
            rehighlight()
            updateCompletion(for: textView)
            if !suppressWriteback {
                writeBack(textView.text)
            }
            host?.gutter.setNeedsDisplay()
            isEditing = false
        }

        func textViewDidChangeSelection(_ textView: UITextView) {
            matchBrackets(in: textView)
        }

        func textView(
            _ textView: UITextView, shouldChangeTextIn range: NSRange,
            replacementText text: String
        ) -> Bool {
            if text == "\n" {
                // Carry the current line's indentation to the new line.
                let before = (textView.text as NSString).substring(to: range.location)
                let lineStart = before.range(of: "\n", options: .backwards)?.upperBound ?? before.startIndex
                let linePrefix = String(before[lineStart...])
                let indent = String(linePrefix.prefix { $0 == " " || $0 == "\t" })
                textView.insertText("\n" + indent)
                return false
            }
            if text == "\t" {
                textView.insertText("    ")
                return false
            }
            return true
        }

        private func writeBack(_ text: String) {
            guard var project = currentProject(),
                let index = project.files.firstIndex(where: { $0.id == fileID })
            else { return }
            project.files[index].contents = text
            project.updatedAt = Date()
            model.save(project)
        }

        // MARK: Highlighting & brackets

        func rehighlight() {
            guard let storage = host?.textView.textStorage else { return }
            highlighter.highlight(storage)
            host?.gutter.setNeedsDisplay()
        }

        private func matchBrackets(in textView: UITextView) {
            let storage = textView.textStorage
            let text = storage.string as NSString
            storage.removeAttribute(.backgroundColor, range: NSRange(location: 0, length: text.length))
            guard textView.selectedRange.length == 0, textView.selectedRange.location > 0 else { return }

            let pairs: [Character: Character] = ["(": ")", "[": "]", "{": "}"]
            let reverse: [Character: Character] = [")": "(", "]": "[", "}": "{"]
            let location = textView.selectedRange.location
            let near = min(location, text.length - 1)
            guard near >= 0 else { return }
            let under = Character(text.substring(with: NSRange(location: near, length: 1)))
            let before = location > 0
                ? Character(text.substring(with: NSRange(location: location - 1, length: 1))) : nil

            var startLocation: Int?
            var opening: Character?
            var forward = true
            if let match = pairs[under] {
                _ = match
                startLocation = near
                opening = under
            } else if let previous = before, pairs[previous] != nil {
                startLocation = location - 1
                opening = previous
            } else if reverse[under] != nil {
                startLocation = near
                opening = under
                forward = false
            } else if let previous = before, reverse[previous] != nil {
                startLocation = location - 1
                opening = previous
                forward = false
            }
            guard let startLocation, let opening else { return }

            if forward, let closing = pairs[opening] {
                var depth = 0
                var index = startLocation
                while index < text.length {
                    let character = Character(text.substring(with: NSRange(location: index, length: 1)))
                    if character == opening { depth += 1 }
                    if character == closing {
                        depth -= 1
                        if depth == 0 {
                            highlightBracket(at: startLocation, and: index, in: storage)
                            return
                        }
                    }
                    index += 1
                }
            } else if !forward, let closing = reverse[opening] {
                var depth = 0
                var index = startLocation
                while index >= 0 {
                    let character = Character(text.substring(with: NSRange(location: index, length: 1)))
                    if character == opening { depth += 1 }
                    if character == closing {
                        depth -= 1
                        if depth == 0 {
                            highlightBracket(at: startLocation, and: index, in: storage)
                            return
                        }
                    }
                    index -= 1
                }
            }
        }

        private func highlightBracket(at first: Int, and second: Int, in storage: NSTextStorage) {
            let color = UIColor.systemYellow.withAlphaComponent(0.28)
            storage.addAttribute(
                .backgroundColor, value: color, range: NSRange(location: first, length: 1))
            storage.addAttribute(
                .backgroundColor, value: color, range: NSRange(location: second, length: 1))
        }

        // MARK: Find & replace

        func findNext(_ needle: String) {
            guard let textView = host?.textView, !needle.isEmpty else { return }
            let text = textView.text as NSString
            let start = textView.selectedRange.location + max(textView.selectedRange.length, 1)
            var searchRange = NSRange(location: min(start, text.length), length: max(text.length - start, 0))
            var found = text.range(of: needle, options: [], range: searchRange)
            if found.location == NSNotFound {
                searchRange = NSRange(location: 0, length: text.length)
                found = text.range(of: needle, options: [], range: searchRange)
            }
            guard found.location != NSNotFound else { return }
            textView.selectedRange = found
            textView.scrollRangeToVisible(found)
        }

        func replace(_ needle: String, _ replacement: String, all: Bool) {
            guard let textView = host?.textView, !needle.isEmpty else { return }
            if all {
                let updated = (textView.text as NSString).replacingOccurrences(of: needle, with: replacement)
                textView.text = updated
                textViewDidChange(textView)
                return
            }
            let selected = textView.selectedRange
            let text = textView.text as NSString
            if selected.length > 0,
                text.substring(with: selected) == needle
            {
                textView.replace(selected, withText: replacement)
                textViewDidChange(textView)
            } else {
                findNext(needle)
            }
        }

        func goToLine(_ line: Int) {
            guard let textView = host?.textView else { return }
            let text = textView.text as NSString
            var current = 1
            var index = 0
            while index < text.length, current < line {
                if text.character(at: index) == 10 { current += 1 }
                index += 1
            }
            let range = NSRange(location: min(index, text.length), length: 0)
            textView.selectedRange = range
            textView.scrollRangeToVisible(range)
        }

        // MARK: Completion

        private func updateCompletion(for textView: UITextView) {
            let word = currentWord(in: textView)
            guard word.count >= 2 else {
                candidates = []
                completionBar.update(with: [])
                return
            }
            var pool = Set(highlighterWords())
            if let project = currentProject() {
                for file in project.files {
                    for symbol in Self.identifiers(in: file.contents) {
                        pool.insert(symbol)
                    }
                }
            }
            candidates = pool
                .filter { $0.lowercased().hasPrefix(word.lowercased()) && $0 != word }
                .sorted()
                .prefix(8)
                .map { $0 }
            completionBar.update(with: candidates)
        }

        private func highlighterWords() -> [String] {
            // Keywords the tokenizer knows for this language.
            switch highlighter.language {
            case .swift:
                return ["func", "return", "import", "let", "var", "public", "private", "guard", "self", "struct", "class", "init"]
            default:
                return ["return", "static", "const", "struct", "void", "int", "char", "include", "define", "if", "else", "for", "while"]
            }
        }

        static func identifiers(in text: String) -> [String] {
            var results: [String] = []
            var current = ""
            for character in text {
                if SyntaxHighlighter.wordCharacter(character) {
                    current.append(character)
                } else {
                    if current.count >= 3, !current.allSatisfy({ $0.isNumber }) {
                        results.append(current)
                    }
                    current = ""
                }
            }
            return results
        }

        private func currentWord(in textView: UITextView) -> String {
            let text = textView.text as NSString
            var location = textView.selectedRange.location
            var word = ""
            while location > 0 {
                let character = Character(text.substring(with: NSRange(location: location - 1, length: 1)))
                guard SyntaxHighlighter.wordCharacter(character) else { break }
                word.insert(character, at: word.startIndex)
                location -= 1
            }
            return word
        }

        private func insert(_ word: String) {
            guard let textView = host?.textView else { return }
            let existing = currentWord(in: textView)
            let range = NSRange(
                location: textView.selectedRange.location - existing.count,
                length: existing.count)
            textView.replace(range, withText: word)
            textViewDidChange(textView)
        }
    }
}

// MARK: - Host view with gutter

final class CodeHostView: UIView {
    let textView = UITextView()
    let gutter = LineNumberView()

    override init(frame: CGRect) {
        super.init(frame: frame)
        backgroundColor = .clear
        gutter.backgroundColor = .clear
        addSubview(gutter)
        addSubview(textView)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override func layoutSubviews() {
        super.layoutSubviews()
        let gutterWidth: CGFloat = 42
        gutter.frame = CGRect(x: 0, y: 0, width: gutterWidth, height: bounds.height)
        textView.frame = CGRect(
            x: gutterWidth, y: 0, width: bounds.width - gutterWidth, height: bounds.height)
    }
}

/// Draws line numbers beside the text, in step with scrolling.
final class LineNumberView: UIView {
    weak var textView: UITextView?

    func sync(with textView: UITextView) {
        self.textView = textView
        NotificationCenter.default.addObserver(
            self, selector: #selector(scrollChanged),
            name: UITextView.textDidChangeNotification, object: textView)
    }

    @objc private func scrollChanged() {
        setNeedsDisplay()
    }

    override func didMoveToWindow() {
        super.didMoveToWindow()
        if let textView {
            textView.panGestureRecognizer.addTarget(self, action: #selector(scrollChanged))
        }
    }

    override func draw(_ rect: CGRect) {
        guard let textView, let context = UIGraphicsGetCurrentContext() else { return }
        let text = textView.text as NSString
        let font = UIFont.monospacedSystemFont(ofSize: 11, weight: .regular)
        let lineHeight = Theme.codeFont.lineHeight
        let inset = textView.textContainerInset.top
        let offset = textView.contentOffset.y

        let attributes: [NSAttributedString.Key: Any] = [
            .font: font,
            .foregroundColor: UIColor.secondaryLabel,
        ]

        var lineNumber = 1
        var index = 0
        while index < text.length {
            let y = inset + CGFloat(lineNumber - 1) * lineHeight - offset
            if y > -lineHeight, y < bounds.height {
                let label = "\(lineNumber)" as NSString
                label.draw(
                    at: CGPoint(x: bounds.width - 8 - label.size(withAttributes: attributes).width, y: y),
                    withAttributes: attributes)
            }
            while index < text.length, text.character(at: index) != 10 {
                index += 1
            }
            index += 1
            lineNumber += 1
        }
        context.setShouldAntialias(true)
    }
}

// MARK: - Completion accessory

final class CompletionBar: UIInputView {
    var onPick: ((String) -> Void)?
    private let stack = UIStackView()
    private var widthConstraint: NSLayoutConstraint?

    override init(frame: CGRect, inputViewStyle: UIInputView.Style) {
        super.init(frame: frame, inputViewStyle: inputViewStyle)
        setup()
    }

    required init?(coder: NSCoder) {
        super.init(coder: coder)
        setup()
    }

    private func setup() {
        autoresizingMask = .flexibleHeight
        backgroundColor = .secondarySystemBackground
        stack.axis = .horizontal
        stack.spacing = 8
        stack.alignment = .center
        stack.translatesAutoresizingMaskIntoConstraints = false
        addSubview(stack)
        NSLayoutConstraint.activate([
            stack.leadingAnchor.constraint(equalTo: leadingAnchor, constant: 12),
            stack.trailingAnchor.constraint(equalTo: trailingAnchor, constant: -12),
            stack.topAnchor.constraint(equalTo: topAnchor, constant: 8),
            stack.bottomAnchor.constraint(equalTo: bottomAnchor, constant: -8),
        ])
        let height = heightAnchor.constraint(equalToConstant: 44)
        height.priority = .defaultHigh
        height.isActive = true
        update(with: [])
    }

    func update(with words: [String]) {
        for view in stack.arrangedSubviews {
            stack.removeArrangedSubview(view)
            view.removeFromSuperview()
        }
        for word in words {
            let button = UIButton(type: .system)
            button.setTitle(word, for: .normal)
            button.titleLabel?.font = UIFont.monospacedSystemFont(ofSize: 13, weight: .medium)
            button.backgroundColor = UIColor.tertiarySystemFill
            button.layer.cornerRadius = 8
            button.contentEdgeInsets = UIEdgeInsets(top: 6, left: 12, bottom: 6, right: 12)
            button.addAction(
                UIAction { [weak self] _ in self?.onPick?(word) }, for: .touchUpInside)
            stack.addArrangedSubview(button)
        }
        isHidden = words.isEmpty
    }
}
