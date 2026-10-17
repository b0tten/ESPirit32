from PySide6.QtWidgets import QApplication, QWidget, QVBoxLayout, QHBoxLayout, QLabel, QPushButton, QFileDialog, QLineEdit, QCheckBox, QSlider
from PySide6.QtGui import QPainter, QColor, QImage
from PySide6.QtCore import Qt, QRect
import sys
from PIL import Image
import struct

class PreviewWidget(QWidget):
    def __init__(self):
        super().__init__()
        self.image = None
        self.commands = None
        self.mode = 'image'
        self.wireframe = False

    def set_image(self, image: QImage):
        self.image = image
        self.commands = None
        self.mode = 'image'
        self.update()

    def set_commands(self, commands, width, height, wireframe=False):
        self.image = None
        self.commands = commands
        self.mode = 'commands'
        self.preview_width = width
        self.preview_height = height
        self.wireframe = wireframe
        self.update()

    def paintEvent(self, event):
        painter = QPainter(self)
        painter.fillRect(self.rect(), QColor(40, 40, 40))

        if self.mode == 'image' and self.image:
            scaled = self.image.scaled(self.width(), self.height(), Qt.KeepAspectRatio, Qt.SmoothTransformation)
            painter.drawImage(QRect(0, 0, scaled.width(), scaled.height()), scaled)
        elif self.mode == 'commands' and self.commands is not None:
            painter.setRenderHint(QPainter.Antialiasing, False)
            scale = min(self.width() / self.preview_width, self.height() / self.preview_height)
            for cmd in self.commands:
                if cmd[0] == 1:
                    _, x, y, w, h, color = cmd
                    rect = QRect(int(x * scale), int(y * scale), int(w * scale), int(h * scale))
                    if self.wireframe:
                        painter.fillRect(rect, (QColor(0, 180, 255, 90)))
                        pen = painter.pen()
                        pen.setColor(QColor(255, 100, 220))
                        pen.setWidth(1)
                        painter.setPen(pen)
                        painter.drawRect(rect)
                    else:
                        painter.setPen(Qt.PenStyle.NoPen)
                        painter.setBrush(QColor(*color))
                        painter.fillRect(rect, QColor(*color))
                elif cmd[0] == 2:
                    _, x, y, color = cmd
                    point_size = max(1, int(scale))
                    rect = QRect(int(x * scale), int(y * scale), point_size, point_size)
                    if self.wireframe:
                        painter.fillRect(rect, QColor(255, 100, 220, 180))
                    else:
                        painter.setPen(QColor(*color))
                        painter.fillRect(rect, QColor(*color))
        else:
            painter.setPen(QColor(180, 180, 180))
            painter.drawText(self.rect(), Qt.AlignCenter, "No preview available")

class Converter(QWidget):
    def __init__(self):
        super().__init__()
        self.last_image = None
        self.last_width = 0
        self.last_height = 0
        self.last_pixels = None
        self.original_width = 0
        self.original_height = 0
        self.preview_widget = PreviewWidget()
        self.warning_label = QLabel("")
        self.warning_label.setStyleSheet("color: red;")
        self.initUI()

    def initUI(self):
        main_layout = QVBoxLayout()

        self.file_edit = QLineEdit()
        browse_btn = QPushButton("Browse")
        browse_btn.clicked.connect(self.browse)

        file_layout = QHBoxLayout()
        file_layout.addWidget(QLabel("PNG File:"))
        file_layout.addWidget(self.file_edit)
        file_layout.addWidget(browse_btn)

        button_layout = QHBoxLayout()
        preview_btn = QPushButton("Preview Image")
        preview_btn.clicked.connect(self.show_preview)
        render_btn = QPushButton("Render")
        render_btn.clicked.connect(self.show_full_render)
        gen_btn = QPushButton("Save as .eimg")
        gen_btn.clicked.connect(self.generate)
        reconstruct_btn = QPushButton("Reconstruct from .eimg")
        reconstruct_btn.clicked.connect(self.verify_binary)


        self.wireframe_checkbox = QCheckBox("Wireframe")
        self.wireframe_checkbox.setChecked(False)
        self.quality_slider = QSlider(Qt.Horizontal)
        self.quality_slider.setRange(0, 50) # 0 to 50 "error" pixels
        self.quality_label = QLabel("Quality: 0")
        self.quality_slider.valueChanged.connect(lambda v: self.quality_label.setText(f"Quality: {v}"))
        

        button_layout.addWidget(self.quality_label)
        button_layout.addWidget(self.quality_slider)

        button_layout.addWidget(preview_btn)
        button_layout.addWidget(render_btn)
        button_layout.addWidget(self.wireframe_checkbox)
        button_layout.addWidget(gen_btn)
        self.warning_label.setFixedHeight(15) # Reserve space for warnings
        self.warning_label.setAlignment(Qt.AlignCenter)
        button_layout.addWidget(reconstruct_btn)

        main_layout.addLayout(file_layout)
        main_layout.addLayout(button_layout)
        main_layout.addWidget(self.warning_label)
        main_layout.addWidget(self.preview_widget)

        self.setLayout(main_layout)
        self.setWindowTitle("ESPirit Image Converter")
        self.resize(670, 495)

    def browse(self):
        file, _ = QFileDialog.getOpenFileName(self, "Select PNG", "", "PNG Files (*.png)")
        if file:
            self.file_edit.setText(file)

    def load_image(self, png_path):
        # 1. Open with Pillow
        img = Image.open(png_path).convert('RGB')
        img.thumbnail((320, 240), Image.Resampling.LANCZOS)
        
        # 2. Save the PILLOW data for the math loops
        self.last_width, self.last_height = img.size
        self.last_pixels = img.load() # This MUST be the Pillow pixel map
        self.last_image = img
        
        # 3. Create a SEPARATE QImage just for the UI display
        # We use the raw bytes from Pillow to feed Qt
        ptr = img.tobytes("raw", "RGB")
        qimg = QImage(ptr, self.last_width, self.last_height, QImage.Format_RGB888)
        
        return qimg.copy() # Return a copy so the pointer doesn't vanish

    def build_commands(self, quality=0):
        width, height = self.last_width, self.last_height
        pixels = self.last_pixels
        mask = [[False for _ in range(width)] for _ in range(height)]
        commands = []

        for y in range(height):
            for x in range(width):
                if mask[y][x]: continue

                target_color = pixels[x, y]
                tr, tg, tb = target_color
                
                # 1. EXPAND WIDTH
                w = 0
                while x + w < width and not mask[y][x + w]:
                    pr, pg, pb = pixels[x + w, y]
                    # Calculate distance (Total RGB difference)
                    diff = abs(tr - pr) + abs(tg - pg) + abs(tb - pb)
                    
                    if diff > quality: # Quality is the threshold
                        break
                    w += 1
                
                # 2. EXPAND HEIGHT
                h = 1
                while y + h < height:
                    row_possible = True
                    for dx in range(w):
                        if mask[y + h][x + dx]:
                            row_possible = False
                            break
                        
                        pr, pg, pb = pixels[x + dx, y + h]
                        diff = abs(tr - pr) + abs(tg - pg) + abs(tb - pb)
                        if diff > quality:
                            row_possible = False
                            break
                    
                    if not row_possible:
                        break
                    h += 1

                # 3. COMMIT
                if w > 1 or h > 1:
                    commands.append((1, x, y, w, h, target_color))
                    for dy in range(h):
                        for dx in range(w):
                            mask[y + dy][x + dx] = True
                else:
                    commands.append((2, x, y, target_color))
                    mask[y][x] = True

        return commands

    def show_preview(self):
        png_path = self.file_edit.text()
        if not png_path:
            return
        qimg = self.load_image(png_path)
        self.warning_label.setText("")
        self.preview_widget.set_image(qimg)

    def show_full_render(self):
        png_path = self.file_edit.text()
        if not png_path:
            return
        self.load_image(png_path)
        commands = self.build_commands( quality=self.quality_slider.value()) # Pass quality from slider
        wireframe = self.wireframe_checkbox.isChecked()
        self.preview_widget.set_commands(commands, self.last_width, self.last_height, wireframe)
        msg = f"Finished! Total amount of commands: {len(commands)}"
        if self.original_width > 320 or self.original_height > 240:
            msg = f"Warning: Image size {self.original_width}x{self.original_height} exceeds 320x240, will be resized. {msg}"
        self.warning_label.setText(msg)

    def generate(self):
        png_path = self.file_edit.text()
        if not png_path:
            return
        self.load_image(png_path)
        if self.original_width > 320 or self.original_height > 240:
            self.warning_label.setText(f"Warning: Image size {self.original_width}x{self.original_height} exceeds 320x240, will be resized.")
        else:
            self.warning_label.setText("")
        commands = self.build_commands( quality=self.quality_slider.value()) # Pass quality from slider
        output_path = png_path.replace('.png', '.eimg')
        with open(output_path, 'wb') as f:
            print(f"STARTING GENERATION: {len(commands)} commands found.")
        
            for i, cmd in enumerate(commands):
                itype = cmd[0]
                x, y = cmd[1], cmd[2]
                color = cmd[-1]
                
                # 1. TRAP THE COLOR: What is actually in the list?
                r, g, b = int(color[0]), int(color[1]), int(color[2])
                
                # 2. THE MATH: Let's see the 565 result before it's packed
                r5 = (r >> 3) & 0x1F
                g6 = (g >> 2) & 0x3F
                b5 = (b >> 3) & 0x1F
                color565 = (r5 << 11) | (g6 << 5) | b5
                
                # Print the first 1000 commands to the console to verify
                if i < 1000:
                    print(f"CMD {i}: RGB({r},{g},{b}) -> 565: {hex(color565)}")

                if itype == 1: # RECT
                    w, h = cmd[3], cmd[4]
                    f.write(struct.pack('<BHHHHH', 1, x, y, w, h, color565))
                else: # PIXEL
                    f.write(struct.pack('<BHHHHH', 2, x, y, 1, 1, color565))
            
            print("GENERATION COMPLETE.")
            print(f"Done! Created {output_path}")
        msg = f"Finished! Total amount of commands: {len(commands)}"
        if self.original_width > 320 or self.original_height > 240:
            msg = f"Warning: Image size {self.original_width}x{self.original_height} exceeds 320x240, will be resized. {msg}"
        self.warning_label.setText(msg)

    def verify_binary(self):
        file_path, _ = QFileDialog.getOpenFileName(self, "Select .eimg to Verify", "", "Esprit Image (*.eimg)")
        if not file_path:
            return

        decoded_commands = []
        try:
            with open(file_path, 'rb') as f:
                # If you added a header (e.g., 'ES'), skip it here
                # f.read(3) 

                while True:
                    chunk = f.read(11)
                    if len(chunk) < 11:
                        break
                    
                    # Unpack using the EXACT same format as the board
                    # <BHHHHH (11 bytes)
                    data = struct.unpack('<BHHHHH', chunk)
                    
                    cmd_type = data[0]
                    x, y, w, h, c565 = data[1], data[2], data[3], data[4], data[5]

                    # Convert RGB565 back to RGB888 for PySide6 display
                    r = (c565 >> 11) & 0x1F
                    g = (c565 >> 5) & 0x3F
                    b = c565 & 0x1F
                    # Scale to 0-255
                    r = (r * 255) // 31
                    g = (g * 255) // 63
                    b = (b * 255) // 31
                    
                    if cmd_type == 1: # Rect
                        decoded_commands.append((1, x, y, w, h, (r, g, b)))
                    elif cmd_type == 2: # Pixel (Uses first 7 bytes of the 11)
                        decoded_commands.append((2, x, y, (r, g, b)))

            # Push to the preview widget to see if it looks right
            self.preview_widget.set_commands(decoded_commands, 320, 240, False)
            print(f"Verified {len(decoded_commands)} commands from binary.")
            
        except Exception as e:
            print(f"Binary Corruption detected: {e}")

if __name__ == '__main__':
    app = QApplication(sys.argv)
    converter = Converter()
    converter.show()
    sys.exit(app.exec())
